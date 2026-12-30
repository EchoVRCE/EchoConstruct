#include <windows.h>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <echo/document-model/minted_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/publish/credentials.hpp>
#include <echo/publish/publish.hpp>
#include <echo/publish/upload.hpp>

namespace pub = echo::publish;
using echo::u8;

namespace {

constexpr const char* kUsage =
    "ec_publish keygen --out <key file>\n"
    "ec_publish init --bucket <dir> --key <key file> --channel <name>\n"
    "ec_publish publish --bucket <dir> --key <key file> --channel <name> --stock-pc <hashes> [--stock-quest <hashes>]\n"
    "                   [--rotate <old .pub>] [--expires-days N] <id>.<platform>.nevrmap...\n"
    "ec_publish revoke --bucket <dir> --key <key file> --channel <name> <id | sha256>\n"
    "ec_publish remove --bucket <dir> --key <key file> --channel <name> <id> [--platform <windows-x86_64 | android-arm64>]\n"
    "ec_publish refresh --bucket <dir> --key <key file> --channel <name> [--expires-days N]\n"
    "ec_publish verify --bucket <dir> --pub <.pub file> --channel <name>\n"
    "ec_publish upload --bucket <dir> --pub-key <.pub file> --channel <name> --endpoint <https://host> --region <region>\n"
    "                  --remote-bucket <name> [--prefix <p>] [--addressing auto|path|virtual] [--parallel 1-8] [--dry-run] [--deep]\n"
    "                  (credentials: ECHO_CDN_ACCESS_KEY_ID + ECHO_CDN_SECRET_ACCESS_KEY, or Publish -> Set credentials)\n"
    "Every signing command keeps the channel's serial floor in <key file>.<channel>.floor (or --floor <file>).\n"
    "--guilds <id,id...> (every signing command): the lobby group ids whose players get the channel; each gets\n"
    "guilds/<id>/manifest, which nEVR v6.18.1 reads. Without it no player of that version finds the channel.\n"
    "--removed-guilds (the same commands): groups taken off --guilds; each gets a manifest with no maps, so its players\n"
    "stop getting the channel's maps at their next fetch. A guild the bucket still lists is taken off only as <id>@<serial>,\n"
    "the serial of its listed copy (the refusal names it), so a command line reused after someone listed it again is\n"
    "refused (PUBLISH.GUILD) instead of emptying their list. The bucket's guilds/ folder is the record: a signing command\n"
    "re-signs every guild there, and refuses (PUBLISH.GUILD) when one is served but named in neither list. upload sends\n"
    "every guild manifest in the folder; --guilds/--removed-guilds there only check that the named ones are present.\n"
    "<key file> is an ec_publish seed or a minisign secret key; a minisign key with a password asks for it.\n";

struct Args {
    std::string command;
    std::map<std::string, std::wstring> options;
    std::vector<std::wstring> positional;
    bool has(const char* name) const { return options.count(name) != 0; }
    std::filesystem::path path(const char* name) const { return options.at(name); }
};

std::string narrow(const std::wstring& w) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::optional<Args> parse(int argc, wchar_t** argv) {
    if (argc < 2) return std::nullopt;
    Args args;
    args.command = narrow(argv[1]);
    for (int i = 2; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a.rfind(L"--", 0) == 0) {
            if (args.command == "upload" && (a == L"--dry-run" || a == L"--deep")) {
                args.options[narrow(a.substr(2))] = L"";
                continue;
            }
            if (i + 1 >= argc) return std::nullopt;
            args.options[narrow(a.substr(2))] = argv[++i];
        } else {
            args.positional.push_back(a);
        }
    }
    return args;
}

int report_failure(std::span<const echo::Diagnostic> diagnostics) {
    for (const auto& d : diagnostics) {
        if (d.severity == echo::Severity::Blocking) {
            std::fprintf(stderr, "FAIL %s: %s%s%s\n", d.code.c_str(), d.message.c_str(), d.subject.empty() ? "" : " | ", echo::persistence::shown_actor_name(d.subject).c_str());
        }
    }
    return 1;
}

// A .pub file is minisign's two lines; the key is the last non-empty one.
std::optional<std::string> read_public_key(const std::filesystem::path& path) {
    std::ifstream in(path);
    std::string line, last;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.empty()) last = line;
    }
    if (last.empty()) return std::nullopt;
    return last;
}

std::unique_ptr<pub::BlobStore> open_store(const Args& args) {
    const std::wstring bucket = args.options.at("bucket");
    if (bucket.rfind(L"s3://", 0) == 0 || bucket.rfind(L"https://", 0) == 0) {
        std::fprintf(stderr, "FAIL PUBLISH.STORE_HOST: the bucket host is not decided yet (open question Q4); publish to a directory.\n");
        return nullptr;
    }
    return pub::dir_store(bucket);
}

// The bucket folder is uploaded as it is, so a key inside it would be published (CODE_AUDIT_EC2 N6). Case-folded,
// and closed when a path cannot be resolved.
bool key_inside_bucket(const std::filesystem::path& key, const std::filesystem::path& bucket) {
    const auto resolved = [](const std::filesystem::path& p) -> std::optional<std::filesystem::path> {
        std::error_code ec;
        const std::filesystem::path full = std::filesystem::absolute(p, ec);
        if (ec) return std::nullopt;
        std::filesystem::path out = std::filesystem::weakly_canonical(full, ec);
        if (ec) return std::nullopt;
        return out;
    };
    const std::optional<std::filesystem::path> k = resolved(key), b = resolved(bucket);
    if (!k || !b) return true;
    const auto folded = [](std::wstring s) {
        for (wchar_t& c : s) c = static_cast<wchar_t>(std::towlower(c));
        return std::filesystem::path(s);
    };
    const std::filesystem::path rel = folded(k->wstring()).lexically_relative(folded(b->wstring()));
    return !rel.empty() && *rel.begin() != L"..";
}

// One line, typed at the console with echo off, or read from a redirected stdin; straight into a registered buffer.
std::optional<pub::SecretString> read_password(const std::filesystem::path& key_file) {
    const HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    const bool console = GetConsoleMode(in, &mode) != 0;
    auto wide = pub::SecretString::zeroed(1024 * sizeof(wchar_t));
    auto text = pub::SecretString::zeroed(1024 * 3);
    if (!wide.ok() || !text.ok()) return std::nullopt;
    std::size_t length = 0;
    if (console) {
        std::fwprintf(stderr, L"Password for %ls: ", key_file.filename().c_str());
        SetConsoleMode(in, (mode | ENABLE_LINE_INPUT) & ~DWORD(ENABLE_ECHO_INPUT));
        auto* chars = reinterpret_cast<wchar_t*>(wide.value().bytes().data());
        DWORD got = 0;
        const bool read = ReadConsoleW(in, chars, 1023, &got, nullptr) != 0;
        SetConsoleMode(in, mode);
        std::fwprintf(stderr, L"\n");
        if (!read) return std::nullopt;
        while (got > 0 && (chars[got - 1] == L'\n' || chars[got - 1] == L'\r')) --got;
        const int n = WideCharToMultiByte(CP_UTF8, 0, chars, static_cast<int>(got), reinterpret_cast<char*>(text.value().bytes().data()),
                                          static_cast<int>(text.value().size()), nullptr, nullptr);
        if (got > 0 && n <= 0) return std::nullopt;
        length = static_cast<std::size_t>(std::max(n, 0));
    } else {
        u8* bytes = text.value().bytes().data();
        DWORD got = 0;
        while (length < text.value().size() && ReadFile(in, bytes + length, 1, &got, nullptr) && got == 1 && bytes[length] != '\n') ++length;
        while (length > 0 && bytes[length - 1] == '\r') --length;
    }
    auto password = pub::SecretString::copy_of(text.value().view().substr(0, length));
    if (!password.ok()) return std::nullopt;
    return std::move(password.value());
}

// --key takes an ec_publish seed file or a minisign secret key (audit F7: a key holder who keeps his minisign key signs
// with it here). The file's bytes live only in a registered buffer, wiped when it goes (audit F3).
std::optional<pub::SigningKey> load_signing_key_file(const std::filesystem::path& path) {
    auto file = pub::read_secret_file(path, 4096);
    const std::span<const u8> bytes = file.ok() ? std::span<const u8>(file.value().bytes()) : std::span<const u8>();
    const pub::KeyForm form = pub::detect_key_form(bytes);
    if (form == pub::KeyForm::Unknown) {
        auto key = pub::load_key(path);   // its refusal names the forms --key takes
        if (!key.ok()) return report_failure(key.diagnostics()), std::nullopt;
        return key.value();
    }
    if (form == pub::KeyForm::MinisignPublic) {
        std::fprintf(stderr, "FAIL PUBLISH.KEY: --key names a public key; signing needs the secret key file.\n");
        return std::nullopt;
    }
    std::optional<pub::SecretString> password;
    if (form == pub::KeyForm::MinisignSecretEncrypted && !(password = read_password(path))) {
        std::fprintf(stderr, "FAIL PUBLISH.KEY_PASSWORD: no password was typed for the minisign key.\n");
        return std::nullopt;
    }
    auto imported = pub::import_key_bytes(bytes, password ? &*password : nullptr);
    if (!imported.ok()) return report_failure(imported.diagnostics()), std::nullopt;
    auto key = pub::signing_key_from_seed(imported.value().key_id, *imported.value().seed);
    if (!key.ok()) return report_failure(key.diagnostics()), std::nullopt;
    return key.value();
}

// An id that does not normalize is kept as typed, so the engine refuses it by name (PUBLISH.GUILD). Blank entries are skipped.
std::vector<std::string> guild_list(const Args& args, const char* option) {
    std::vector<std::string> guilds;
    if (!args.has(option)) return guilds;
    const std::string text = narrow(args.options.at(option));
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t comma = std::min(text.find(',', at), text.size());
        const std::string entry = text.substr(at, comma - at);
        at = comma + 1;
        if (entry.find_first_not_of(" \t") == std::string::npos) continue;
        guilds.push_back(pub::normalize_guild_id(entry).value_or(entry));
    }
    return guilds;
}

// --removed-guilds "g@12,h": "@12" names the listed copy that removal takes off (ChannelOptions::removed_over). An entry
// whose serial does not read is kept as typed, so the engine refuses it by name.
std::vector<std::string> removed_guild_list(const Args& args, std::map<std::string, std::uint64_t, std::less<>>* over) {
    std::vector<std::string> guilds = guild_list(args, "removed-guilds");
    for (std::string& entry : guilds) {
        const std::size_t at = entry.find('@');
        if (at == std::string::npos) continue;
        const std::string serial_text = entry.substr(at + 1);
        std::uint64_t serial = 0;
        const auto [end, error] = std::from_chars(serial_text.data(), serial_text.data() + serial_text.size(), serial);
        const std::optional<std::string> id = pub::normalize_guild_id(entry.substr(0, at));
        if (error != std::errc() || end != serial_text.data() + serial_text.size() || !id) continue;
        entry = *id;
        if (over) (*over)[entry] = serial;
    }
    return guilds;
}

// After the run, when no guild lists the channel: the bucket's own guild copies were counted in, so this is true.
void warn_without_guilds(std::uint64_t listed_guilds) {
    if (listed_guilds == 0)
        std::printf("WARNING PUBLISH.NO_GUILD: no guild lists this channel (none in --guilds or in the bucket), so no nEVR v6.18.1 "
                    "player gets its maps.\n");
}

std::optional<pub::ChannelOptions> channel_options(const Args& args, pub::BlobStore* store) {
    if (key_inside_bucket(args.path("key"), args.path("bucket"))) {
        std::fprintf(stderr, "FAIL PUBLISH.KEY_PLACE: the signing key is inside --bucket, which is uploaded. Keep the key outside the bucket folder.\n");
        return std::nullopt;
    }
    const auto key = load_signing_key_file(args.path("key"));
    if (!key) return std::nullopt;
    pub::ChannelOptions opts;
    opts.store = store;
    opts.key = *key;
    opts.channel = narrow(args.options.at("channel"));
    opts.guilds = guild_list(args, "guilds");
    opts.removed_guilds = removed_guild_list(args, &opts.removed_over);
    opts.floor_file = args.has("floor") ? args.path("floor") : pub::default_floor_file(args.path("key"), opts.channel);
    if (args.has("expires-days")) opts.expires_days = static_cast<unsigned>(std::wcstoul(args.options.at("expires-days").c_str(), nullptr, 10));
    if (args.has("rotate")) {
        opts.rotate_from = read_public_key(args.path("rotate"));
        if (!opts.rotate_from) {
            std::fprintf(stderr, "FAIL PUBLISH.ARGS: --rotate names no readable public key file.\n");
            return std::nullopt;
        }
    }
    return opts;
}

void print_report(const pub::PublishReport& r) {
    std::printf("uploaded %llu blobs (%llu bytes), skipped %llu already present; serial %llu%s\n",
                static_cast<unsigned long long>(r.uploaded), static_cast<unsigned long long>(r.uploaded_bytes),
                static_cast<unsigned long long>(r.skipped), static_cast<unsigned long long>(r.serial),
                r.manifest_written ? ", manifest signed and written" : ", manifest unchanged");
    if (r.guild_manifests_written > 0)
        std::printf("signed %llu guild manifests\n", static_cast<unsigned long long>(r.guild_manifests_written));
    warn_without_guilds(r.listed_guilds);
}

int keygen(const Args& args) {
    if (!args.has("out")) return std::fprintf(stderr, "%s", kUsage), 2;
    const auto out = args.path("out");
    if (auto s = pub::write_new_key(out); !s.ok()) return report_failure(s.diagnostics());
    auto key = pub::load_key(out);
    if (!key.ok()) return report_failure(key.diagnostics());
    auto pub_path = out;
    pub_path += ".pub";
    const std::string line = pub::public_key_line(key.value());
    std::ofstream(pub_path, std::ios::binary) << "untrusted comment: ec_publish public key " << pub::hex_of(key.value().key_id) << "\n"
                                              << line << "\n";
    std::printf("wrote the key file and %s\npublic key (for maps.trusted_keys): %s\n", echo::path_utf8(pub_path.filename()).c_str(), line.c_str());
    return 0;
}

std::optional<pub::S3Settings::Addressing> addressing_of(const std::wstring& text) {
    if (text == L"auto") return pub::S3Settings::Addressing::Auto;
    if (text == L"path") return pub::S3Settings::Addressing::Path;
    if (text == L"virtual") return pub::S3Settings::Addressing::Virtual;
    return std::nullopt;
}

void print_warnings(std::span<const echo::Diagnostic> diagnostics) {
    for (const auto& d : diagnostics)
        if (d.severity == echo::Severity::Warning) std::printf("WARNING %s: %s\n", d.code.c_str(), d.message.c_str());
}

// The folder's current channel to a hosted S3 bucket: blobs first, each confirmed, the manifest last (CDN_UPLOAD_DESIGN §4.2).
// Credentials come only from the ECHO_CDN_* variables or Credential Manager, never from a flag.
int upload(const Args& args) {
    for (const char* required : {"pub-key", "endpoint", "region", "remote-bucket"})
        if (!args.has(required)) return std::fprintf(stderr, "%s", kUsage), 2;
    const auto line = read_public_key(args.path("pub-key"));
    if (!line) return std::fprintf(stderr, "FAIL PUBLISH.ARGS: --pub-key names no readable public key file.\n"), 1;
    pub::S3Settings settings;
    settings.endpoint = narrow(args.options.at("endpoint"));
    settings.region = narrow(args.options.at("region"));
    settings.bucket = narrow(args.options.at("remote-bucket"));
    if (args.has("prefix")) settings.prefix = narrow(args.options.at("prefix"));
    if (args.has("addressing")) {
        const auto addressing = addressing_of(args.options.at("addressing"));
        if (!addressing) return std::fprintf(stderr, "%s", kUsage), 2;
        settings.addressing = *addressing;
    }
    unsigned parallel = 4;
    if (args.has("parallel")) {
        parallel = static_cast<unsigned>(std::wcstoul(args.options.at("parallel").c_str(), nullptr, 10));
        if (parallel < 1 || parallel > 8) return std::fprintf(stderr, "FAIL PUBLISH.ARGS: --parallel is 1 to 8.\n"), 1;
    }
    if (auto s = pub::validate(settings); !s.ok()) return report_failure(s.diagnostics());
    auto credentials = pub::find_credentials(settings);
    if (!credentials.ok()) return report_failure(credentials.diagnostics());
    if (credentials.value().second == pub::CredSource::Environment)
        std::printf("credentials come from environment variables; crash dumps may contain them\n");
    const std::string channel = narrow(args.options.at("channel"));
    auto remote = pub::s3_remote(settings, channel, std::move(credentials.value().first));
    if (!remote.ok()) return report_failure(remote.diagnostics());
    auto source = pub::folder_source(args.path("bucket"));

    pub::UploadOptions options;
    options.remote = remote.value().get();
    options.source = source.get();
    options.channel = channel;
    options.public_key_line = *line;
    options.guilds = guild_list(args, "guilds");
    options.removed_guilds = removed_guild_list(args, nullptr);
    options.parallel = parallel;
    options.plan_only = args.has("dry-run");
    options.deep = args.has("deep");
    const auto result = pub::upload_channel(options);
    print_warnings(result.diagnostics());
    if (!result.ok()) return report_failure(result.diagnostics());
    const pub::UploadReport& r = result.value();
    std::printf("%s: %llu blobs in the manifest, %llu already there, %llu to upload; uploaded %llu (%llu bytes)\n",
                remote.value()->describe().c_str(), static_cast<unsigned long long>(r.blobs_in_manifest),
                static_cast<unsigned long long>(r.already_there), static_cast<unsigned long long>(r.to_upload),
                static_cast<unsigned long long>(r.uploaded), static_cast<unsigned long long>(r.uploaded_bytes));
    if (options.deep)
        std::printf("deep check: %llu damaged, %llu unverified\n", static_cast<unsigned long long>(r.damaged),
                    static_cast<unsigned long long>(r.unverified));
    if (options.plan_only)
        std::printf("dry run: serial %llu, %s; nothing was written\n", static_cast<unsigned long long>(r.local_serial),
                    r.remote_was_current ? "the hosted manifest is current" : "the manifest would go last");
    else
        std::printf("serial %llu: %s\n", static_cast<unsigned long long>(r.local_serial),
                    r.manifest_written ? "manifest written last" : "the hosted manifest was already current");
    const std::uint64_t guild_count = r.listed_guilds + r.removed_guilds;
    if (!options.plan_only && guild_count > 0)
        std::printf("guild manifests: %llu written, %llu already current\n", static_cast<unsigned long long>(r.guild_manifests_written),
                    static_cast<unsigned long long>(guild_count - r.guild_manifests_written));
    warn_without_guilds(r.listed_guilds);
    return 0;
}

int run(const Args& args) {
    if (args.command == "keygen") return keygen(args);
    if (!args.has("bucket") || !args.has("channel")) return std::fprintf(stderr, "%s", kUsage), 2;
    auto store = open_store(args);
    if (!store) return 1;
    if (args.command == "upload") return upload(args);

    if (args.command == "verify") {
        if (!args.has("pub")) return std::fprintf(stderr, "%s", kUsage), 2;
        const auto line = read_public_key(args.path("pub"));
        if (!line) return std::fprintf(stderr, "FAIL PUBLISH.ARGS: --pub names no readable public key file.\n"), 1;
        const auto r = pub::verify_channel(*store, *line, narrow(args.options.at("channel")));
        if (!r.ok()) return report_failure(r.diagnostics());
        std::printf("verified serial %llu, expires %s, %llu blobs re-hashed\n", static_cast<unsigned long long>(r.value().serial),
                    r.value().expires.c_str(), static_cast<unsigned long long>(r.value().blobs_checked));
        return 0;
    }
    if (!args.has("key")) return std::fprintf(stderr, "%s", kUsage), 2;
    auto opts = channel_options(args, store.get());
    if (!opts) return 1;

    echo::Result<pub::PublishReport> result;
    if (args.command == "init") {
        if (!args.positional.empty()) return std::fprintf(stderr, "%s", kUsage), 2;
        result = pub::init_channel(*opts);
    } else if (args.command == "remove") {
        if (args.positional.size() != 1) return std::fprintf(stderr, "%s", kUsage), 2;
        result = pub::remove_map(*opts, narrow(args.positional[0]), args.has("platform") ? narrow(args.options.at("platform")) : std::string{});
    } else if (args.command == "publish") {
        if (!args.has("stock-pc") || args.positional.empty()) return std::fprintf(stderr, "%s", kUsage), 2;
        const auto stock = pub::load_stock_list(args.path("stock-pc"));
        if (!stock.ok()) return report_failure(stock.diagnostics());
        echo::Result<std::unique_ptr<pub::StockList>> quest_stock;
        if (args.has("stock-quest")) {
            quest_stock = pub::load_stock_list(args.path("stock-quest"));
            if (!quest_stock.ok()) return report_failure(quest_stock.diagnostics());
        }
        std::vector<std::filesystem::path> packages(args.positional.begin(), args.positional.end());
        const auto scratch = std::filesystem::temp_directory_path() / ("ec_publish_" + std::to_string(GetCurrentProcessId()));
        result = pub::publish(*opts, packages, *stock.value(), quest_stock.ok() ? quest_stock.value().get() : nullptr, scratch);
        std::error_code ec;
        std::filesystem::remove_all(scratch, ec);
    } else if (args.command == "revoke") {
        if (args.positional.size() != 1) return std::fprintf(stderr, "%s", kUsage), 2;
        result = pub::revoke(*opts, narrow(args.positional[0]));
    } else if (args.command == "refresh") {
        result = pub::refresh(*opts);
    } else {
        return std::fprintf(stderr, "%s", kUsage), 2;
    }
    if (!result.ok()) return report_failure(result.diagnostics());
    print_report(result.value());
    return 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    const auto args = parse(argc, argv);
    if (!args) {
        std::fprintf(stderr, "%s", kUsage);
        return 2;
    }
    return run(*args);
}

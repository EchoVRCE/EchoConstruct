#include "dll_store.hpp"

#include <echo/scripting/stock_lift.hpp>

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "../../../tests/scratch_guard.hpp"

namespace fs = std::filesystem;
namespace es = echo::script;
using echo::u64;
using echo::u8;

namespace dll_store {
namespace {

Options g_options;
Counts  g_counts;
u64     g_recheck_seed = 0;

std::optional<std::vector<u8>> read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return std::nullopt;
    std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad()) return std::nullopt;
    return bytes;
}

bool write_file(const fs::path& p, std::span<const u8> bytes) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    out.close();
    return static_cast<bool>(out);
}

std::span<const u8> bytes_of(std::string_view text) { return {reinterpret_cast<const u8*>(text.data()), text.size()}; }
std::string sha(std::span<const u8> bytes) { return es::container_sha256(bytes); }

// Length-prefixed, so no two field lists give one key.
void field(std::string& key, std::string_view value) {
    key += std::to_string(value.size());
    key += ':';
    key += value;
}
void field_path(std::string& key, const fs::path& p) {
    const std::wstring& w = p.native();
    field(key, std::string_view(reinterpret_cast<const char*>(w.data()), w.size() * sizeof(wchar_t)));
}

// Every file under the toolset's bin folder by name, size and write time, and the compiler's and linker's own
// binaries by content too. Computed once per folder; empty when the folder cannot be read.
std::optional<std::string> tools_fingerprint(const fs::path& bin) {
    static std::mutex mutex;
    static std::map<fs::path, std::optional<std::string>> known;
    std::lock_guard lock(mutex);
    if (const auto it = known.find(bin); it != known.end()) return it->second;
    std::optional<std::string>& print = known[bin];
    std::error_code ec;
    std::vector<fs::path> files;
    for (auto it = fs::recursive_directory_iterator(bin, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (it->is_regular_file(ec)) files.push_back(it->path());
        if (ec) return print;
    }
    if (ec || files.empty()) return print;
    std::sort(files.begin(), files.end());
    std::string text;
    for (const fs::path& f : files) {
        const auto size = fs::file_size(f, ec);
        if (ec) return print;
        const auto written = fs::last_write_time(f, ec);
        if (ec) return print;
        field_path(text, f.lexically_relative(bin));
        field(text, std::to_string(size) + " " + std::to_string(written.time_since_epoch().count()));
    }
    for (const char* name : {"cl.exe", "c1xx.dll", "c2.dll", "link.exe", "mspdbcore.dll", "mspdb140.dll", "msobj140.dll"}) {
        field(text, std::string_view(name));
        if (!fs::exists(bin / name, ec)) {
            field(text, std::string_view("absent"));
            continue;
        }
        const auto bytes = read_file(bin / name);
        if (!bytes) return print;
        field(text, sha(*bytes));
    }
    print = std::move(text);
    return print;
}

// Tokens whose value comes from the clock, the file system or the source file's own path, so the compiler's output
// is not a function of the bytes alone.
constexpr std::string_view kUnpinnedTokens[] = {"__DATE__", "__TIME__", "__TIMESTAMP__", "__FILE", "__builtin_FILE",
                                                "__has_include"};

// Translation phase 2: backslash-newline splices removed, so a directive split across lines is still seen.
std::string spliced(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\\') {
            std::size_t j = i + 1;
            if (j < text.size() && text[j] == '\r') ++j;
            if (j < text.size() && text[j] == '\n') {
                i = j;
                continue;
            }
        }
        out += text[i];
    }
    return out;
}

bool starts_with_word(std::string_view s, std::string_view word) {
    return s.starts_with(word) &&
           (s.size() == word.size() || !(std::isalnum(static_cast<unsigned char>(s[word.size()])) || s[word.size()] == '_'));
}

std::string_view skip_blanks(std::string_view s) {
    const std::size_t i = s.find_first_not_of(" \t\f\v\r");
    return i == std::string_view::npos ? std::string_view() : s.substr(i);
}

// Adds every file `raw` includes to `files` (path -> sha256), following the includes inside them. False when an
// input cannot be pinned: an include that is not a quoted path to an existing file (a relative one is pinned only
// inside a header, where cl looks in the header's own folder first), a module import, or an unpinned token.
bool pin_includes(std::string_view raw, const fs::path& includer_dir, std::map<fs::path, std::string>& files, int depth) {
    if (depth > 32) return false;
    const std::string text = spliced(raw);
    for (const std::string_view token : kUnpinnedTokens) {
        if (text.find(token) != std::string::npos) return false;
    }
    for (std::size_t at = 0; at < text.size();) {
        std::size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string_view line = skip_blanks(std::string_view(text).substr(at, end - at));
        at = end + 1;
        if (starts_with_word(line, "import") || starts_with_word(line, "export") || starts_with_word(line, "module")) return false;
        const std::size_t intro = line.starts_with('#') ? 1 : line.starts_with("%:") ? 2 : 0;
        if (intro == 0) continue;
        line = skip_blanks(line.substr(intro));
        if (starts_with_word(line, "import") || starts_with_word(line, "using")) return false;
        if (!starts_with_word(line, "include")) continue;
        line = skip_blanks(line.substr(7));
        const std::size_t close = line.starts_with('"') ? line.find('"', 1) : std::string_view::npos;
        if (close == std::string_view::npos) return false;
        const fs::path name(std::string(line.substr(1, close - 1)));
        if (!name.is_absolute() && (includer_dir.empty() || name.has_root_name() || name.has_root_directory())) return false;
        const fs::path file = (name.is_absolute() ? name : includer_dir / name).lexically_normal();
        std::error_code ec;
        if (!fs::is_regular_file(file, ec)) return false;
        if (files.contains(file)) continue;
        const auto bytes = read_file(file);
        if (!bytes) return false;
        files[file] = g_options.mutant == Mutant::IgnoreHeaders ? std::string() : sha(*bytes);
        if (!pin_includes(std::string_view(reinterpret_cast<const char*>(bytes->data()), bytes->size()), file.parent_path(),
                          files, depth + 1)) {
            return false;
        }
    }
    return true;
}

std::optional<std::string> store_digest(const es::MsvcToolset& toolset, std::string_view cpp, const std::string& file_name,
                                        const fs::path& build_dir) {
    const std::optional<std::string> tools = tools_fingerprint(toolset.bin);
    if (!tools) return std::nullopt;
    const std::string recipe = es::script_build_recipe();
    std::map<fs::path, std::string> headers;
    if (!pin_includes(cpp, {}, headers, 0) || !pin_includes(recipe, {}, headers, 0)) return std::nullopt;
    const std::wstring env = es::script_build_environment(toolset);
    std::string key;
    field(key, std::string_view("mod_load dll-store 1"));
    field(key, std::to_string(es::kScriptBuildRevision));
    field(key, cpp);
    field(key, recipe);
    field(key, std::string_view(reinterpret_cast<const char*>(env.data()), env.size() * sizeof(wchar_t)));
    field_path(key, toolset.bin);
    field(key, toolset.version);
    field(key, *tools);
    field(key, file_name);
    field_path(key, build_dir);
    // cl reads a BOM-less source in the ANSI code page.
    field(key, std::to_string(GetACP()) + " " + std::to_string(GetOEMCP()));
    for (const auto& [path, hash] : headers) {
        field_path(key, path);
        field(key, hash);
    }
    std::string digest = sha(bytes_of(key));
    if (digest.size() != 64) return std::nullopt;
    return digest;
}

struct Entry {
    std::vector<u8> dll, pdb;
};

fs::path entry_file(const std::string& digest, std::string_view ext) { return g_options.root / "entries" / (digest + std::string(ext)); }

std::string stamp_text(const Entry& e) { return sha(e.dll) + " " + sha(e.pdb) + "\n"; }

// `<digest>.sha` is written last and names both files' hashes, so a half-written or altered entry is never served.
std::optional<Entry> read_entry(const std::string& digest) {
    const fs::path stamp = entry_file(digest, ".sha");
    const auto text = read_file(stamp);
    if (!text) return std::nullopt;
    auto dll = read_file(entry_file(digest, ".dll"));
    auto pdb = read_file(entry_file(digest, ".pdb"));
    if (!dll || !pdb) return std::nullopt;
    Entry e{std::move(*dll), std::move(*pdb)};
    if (g_options.mutant != Mutant::NoVerify) {
        if (std::string(text->begin(), text->end()) != stamp_text(e)) return std::nullopt;
        if (!es::pe_validate(e.dll, digest).ok()) return std::nullopt;
    }
    std::error_code ec;
    fs::last_write_time(stamp, fs::file_time_type::clock::now(), ec);   // most recently used, for trim
    return e;
}

void write_entry(const std::string& digest, const Entry& e) {
    std::error_code ec;
    fs::create_directories(g_options.root / "entries", ec);
    fs::remove(entry_file(digest, ".sha"), ec);
    const std::string stamp = stamp_text(e);
    const std::pair<std::string_view, std::span<const u8>> files[] = {{".dll", e.dll}, {".pdb", e.pdb}, {".sha", bytes_of(stamp)}};
    for (const auto& [ext, bytes] : files) {
        const fs::path tmp = entry_file(digest, std::string(ext) + ".tmp");
        if (!write_file(tmp, bytes)) return;
        fs::rename(tmp, entry_file(digest, ext), ec);
        if (ec) return;
    }
}

// One build folder per module name, so a module always compiles at the same path and its PDB matches the stored one.
// A second process wanting the folder (another census on this build dir) builds outside the store instead of waiting.
class FolderLock {
public:
    explicit FolderLock(const fs::path& file)
        : h_(CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE,
                         nullptr)) {}
    ~FolderLock() {
        if (held()) CloseHandle(h_);
    }
    FolderLock(const FolderLock&) = delete;
    FolderLock& operator=(const FolderLock&) = delete;
    bool held() const { return h_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE h_;
};

bool rechecked(const std::string& digest) {
    u64 z = std::stoull(digest.substr(0, 16), nullptr, 16) ^ g_recheck_seed;   // splitmix64
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return g_options.recheck_percent > 0 && (z ^ (z >> 31)) % 100 < g_options.recheck_percent;
}

echo::Result<es::BuiltScriptModule> place(const Entry& e, const std::string& file_name, std::string_view cpp,
                                          const fs::path& work_dir) {
    const std::string stem = file_name.substr(0, file_name.size() - 4);
    std::error_code ec;
    fs::create_directories(work_dir, ec);
    es::BuiltScriptModule out{work_dir / file_name, work_dir / (stem + ".pdb")};
    if (!write_file(out.dll, e.dll) || !write_file(out.pdb, e.pdb) || !write_file(work_dir / (stem + ".cpp"), bytes_of(cpp))) {
        echo::Result<es::BuiltScriptModule> failed;
        failed.add(echo::Diagnostic{.severity = echo::Severity::Blocking,
                                    .code = "SCR.BUILD.WORK_DIR",
                                    .message = "could not write the stored module into " + work_dir.string() + ".",
                                    .subject = file_name});
        return failed;
    }
    return out;
}

}  // namespace

void configure(Options options) {
    g_options = std::move(options);
    // The key holds the build folder's absolute path, which the objects' debug records name.
    if (!g_options.root.empty()) g_options.root = fs::absolute(g_options.root);
    g_counts = {};
    g_recheck_seed = (static_cast<u64>(std::random_device{}()) << 32) | std::random_device{}();
}

bool enabled() { return !g_options.root.empty(); }

const Counts& counts() { return g_counts; }

void trim(std::uintmax_t max_bytes) {
    if (!enabled()) return;
    struct Stored {
        fs::file_time_type used;
        std::string        digest;
        std::uintmax_t     bytes;
    };
    std::vector<Stored> stored;
    std::uintmax_t total = 0;
    std::error_code ec;
    const fs::path dir = g_options.root / "entries";
    for (auto it = fs::directory_iterator(dir, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        const fs::path p = it->path();
        const std::string ext = p.extension().string();
        if (ext == ".tmp" || ((ext == ".dll" || ext == ".pdb") && !fs::exists(entry_file(p.stem().string(), ".sha")))) {
            fs::remove(p, ec);
            ec.clear();
            continue;
        }
        if (ext != ".sha") continue;
        const std::string digest = p.stem().string();
        std::uintmax_t bytes = 0;
        for (const char* part : {".sha", ".dll", ".pdb"}) {
            const auto size = fs::file_size(entry_file(digest, part), ec);
            if (!ec) bytes += size;
            ec.clear();
        }
        stored.push_back({fs::last_write_time(p, ec), digest, bytes});
        ec.clear();
        total += bytes;
    }
    std::sort(stored.begin(), stored.end(), [](const Stored& a, const Stored& b) { return a.used < b.used; });
    for (const Stored& s : stored) {
        if (total <= max_bytes) break;
        for (const char* part : {".sha", ".dll", ".pdb"}) fs::remove(entry_file(s.digest, part), ec);
        total -= s.bytes;
    }
}

echo::Result<es::BuiltScriptModule> build_script_dll(const es::MsvcToolset& toolset, std::string_view cpp,
                                                     const echo::keys::MapScopedKey& asset, const fs::path& work_dir) {
    if (!enabled()) return es::build_script_dll(toolset, cpp, asset, work_dir);
    const std::string file_name = es::script_dll_file_name(asset.hash);
    const std::string stem = file_name.substr(0, file_name.size() - 4);
    const fs::path build_dir = g_options.root / "build" / stem;
    std::error_code ec;
    fs::create_directories(build_dir.parent_path(), ec);
    const FolderLock lock(g_options.root / "build" / (stem + ".lock"));
    const std::optional<std::string> digest = lock.held() ? store_digest(toolset, cpp, file_name, build_dir) : std::nullopt;
    if (!digest) {
        ++g_counts.bypassed;
        return es::build_script_dll(toolset, cpp, asset, work_dir);
    }
    const std::optional<Entry> entry = read_entry(*digest);
    if (entry && !rechecked(*digest)) {
        ++g_counts.hits;
        return place(*entry, file_name, cpp, work_dir);
    }
    const auto built = es::build_script_dll(toolset, cpp, asset, build_dir);
    std::optional<std::vector<u8>> dll, pdb;
    if (built.ok()) {
        dll = read_file(built.value().dll);
        pdb = read_file(built.value().pdb);
    }
    fs::remove_all(build_dir, ec);
    if (!dll || !pdb) {
        // Built again where the plain build runs, so a refusal names the same log path with or without the store.
        ++g_counts.bypassed;
        return es::build_script_dll(toolset, cpp, asset, work_dir);
    }
    const Entry fresh{std::move(*dll), std::move(*pdb)};
    if (entry) {
        ++g_counts.rechecked;
        if (entry->dll != fresh.dll) {
            ++g_counts.mismatched;
            std::printf("DLL-STORE MISMATCH %s (%s): the stored DLL differs from a fresh build of the same key\n",
                        file_name.c_str(), digest->c_str());
            write_entry(*digest, fresh);
        }
    } else {
        ++g_counts.built;
        write_entry(*digest, fresh);
    }
    return place(fresh, file_name, cpp, work_dir);
}

int run_check(int argc, char** argv) {
    if (argc < 3) {
        std::printf("usage: mod_load --dll-store-check <work-dir> [--mutant ignore-headers|no-verify]\n");
        return 2;
    }
    const fs::path work = fs::absolute(argv[2]);
    Mutant mutant = Mutant::None;
    for (int i = 3; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--mutant" && i + 1 < argc && std::string_view(argv[i + 1]) == "ignore-headers") {
            mutant = Mutant::IgnoreHeaders;
        } else if (arg == "--mutant" && i + 1 < argc && std::string_view(argv[i + 1]) == "no-verify") {
            mutant = Mutant::NoVerify;
        } else {
            std::printf("unknown or incomplete option: %s\n", argv[i]);
            return 2;
        }
        ++i;
    }
    const auto toolset = es::find_script_toolset();
    if (!toolset.ok()) {
        std::printf("FAIL no script toolset: %s\n", toolset.diagnostics().front().message.c_str());
        return 1;
    }
    const auto key = echo::keys::map_scoped("dll_store_check", "probe");
    if (!key.ok()) {
        std::printf("FAIL no module key\n");
        return 1;
    }
    std::error_code ec;
    if (!echo::test::claim_scratch(work)) return 2;
    const fs::path header = work / "probe.h";
    const fs::path store = work / "store";
    const fs::path ours = work / "ours";

    int failures = 0;
    const auto check = [&](bool ok, const std::string& what) {
        std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
        if (!ok) ++failures;
    };
    const auto build = [&](const std::string& tu) -> std::optional<std::vector<u8>> {
        const auto built = dll_store::build_script_dll(toolset.value(), tu, key.value(), ours);
        if (!built.ok()) {
            for (const echo::Diagnostic& d : built.diagnostics()) std::printf("  build refused: %s %s\n", d.code.c_str(), d.message.substr(0, 200).c_str());
            return std::nullopt;
        }
        return read_file(built.value().dll);
    };
    const auto set_header = [&](std::string_view text) { return write_file(header, bytes_of(text)); };
    const std::string tu = "#include \"" + header.generic_string() + "\"\n"
                           "extern \"C\" void setup_bindings(int* out) { *out = PROBE_VALUE; }\n";

    configure({store, 0, mutant});
    check(set_header("#define PROBE_VALUE 1\n"), "the probe header is written");
    const u64 calls = es::script_compiler_invocations();
    const auto first = build(tu);
    check(first && counts().built == 1 && counts().hits == 0, "a new key is built and stored");
    const auto again = build(tu);
    check(again && first && *again == *first && counts().hits == 1 && es::script_compiler_invocations() == calls + 1,
          "the same key is served from the store without starting cl.exe");

    check(set_header("#define PROBE_VALUE 2\n"), "the probe header is rewritten");
    const auto changed = build(tu);
    check(changed && first && *changed != *first && counts().built == 2, "a changed header rebuilds the DLL");

    // A byte of the DOS stub: the image still validates, only the entry's own hash can tell.
    std::size_t flipped = 0;
    for (auto it = fs::directory_iterator(store / "entries", ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        if (it->path().extension() != ".dll") continue;
        auto bytes = read_file(it->path());
        if (!bytes || bytes->size() < 0x60) continue;
        (*bytes)[0x50] ^= 0x20;
        if (write_file(it->path(), *bytes)) ++flipped;
    }
    check(flipped == 2, "both stored DLLs are corrupted by one byte");
    const auto rebuilt = build(tu);
    check(rebuilt && changed && *rebuilt == *changed && counts().built == 3, "a corrupted entry is rebuilt, never served");

    const std::size_t bypassed = counts().bypassed;
    check(build("extern \"C\" void setup_bindings(int* out) { *out = sizeof(__TIME__); }\n").has_value() &&
              counts().bypassed == bypassed + 1,
          "a TU that reads the clock is built outside the store");
    build("#include \"probe.h\"\nextern \"C\" void setup_bindings(int* out) { *out = PROBE_VALUE; }\n");
    check(counts().bypassed == bypassed + 2, "a TU with a relative include is built outside the store");

    configure({store, 100, mutant});
    const auto recheck = build(tu);
    check(recheck && changed && *recheck == *changed && counts().rechecked == 1 && counts().mismatched == 0,
          "a rechecked hit rebuilds byte-identical");
    // A valid entry with another DLL under this key: only a rebuild and byte compare can tell.
    std::size_t planted = 0;
    for (auto it = fs::directory_iterator(store / "entries", ec); first && changed && !ec && it != fs::directory_iterator(); it.increment(ec)) {
        if (it->path().extension() != ".sha") continue;
        const fs::path dll_file = fs::path(it->path()).replace_extension(".dll");
        const auto dll = read_file(dll_file);
        const auto pdb = read_file(fs::path(it->path()).replace_extension(".pdb"));
        if (!dll || !pdb || *dll != *changed) continue;
        const Entry swapped{*first, *pdb};
        if (write_file(dll_file, swapped.dll) && write_file(it->path(), bytes_of(stamp_text(swapped)))) ++planted;
    }
    const auto caught = build(tu);
    check(planted == 1 && caught && changed && *caught == *changed && counts().mismatched == 1,
          "a stored DLL unlike a fresh build of its key is reported as a mismatch, and the fresh one is used");

    configure({});
    std::printf("%s dll-store check: %d failures\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}

}  // namespace dll_store

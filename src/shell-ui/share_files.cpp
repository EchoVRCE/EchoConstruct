#include <ui/share_files.hpp>

#include <ui/gamemode_build.hpp>
#include <ui/generated_content.hpp>
#include <ui/prefabs.hpp>

#include <echo/distribution/play.hpp>
#include <echo/document-model/kit.hpp>
#include <echo/foundation/outside_name.hpp>
#include <echo/importers/model_import.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/mcp/json.hpp>
#include <echo/persistence/minted_name.hpp>
#include <echo/persistence/project.hpp>

#include <miniz.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <mutex>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace echo::ui {
namespace fs = std::filesystem;
using mcp::Json;
namespace {

constexpr std::string_view kManifestEntry = "share.json";
constexpr std::string_view kAssetPrefix = "assets/";
constexpr std::string_view kKitExtension = ".tsv";
constexpr u64 kMaxEntryBytes = 64ull << 20;
constexpr u64 kMaxTotalBytes = 256ull << 20;
constexpr u64 kMaxEntries = 1024;
constexpr u64 kBombRatio = 200;
constexpr u64 kRatioCheckFloor = 1ull << 20;

Diagnostic blocking(std::string code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}
Diagnostic info(std::string code, std::string message, std::string subject = {}) {
    return {Severity::Info, std::move(code), std::move(message), std::move(subject), {}};
}
template <class T>
Result<T> refuse(std::string code, std::string message, std::string subject = {}) {
    return std::vector{blocking(std::move(code), std::move(message), std::move(subject))};
}
template <class T, class U>
Result<T> forward(const U& failed) {
    return std::vector<Diagnostic>(failed.diagnostics().begin(), failed.diagnostics().end());
}

std::vector<fs::path> files_named_after(const fs::path& base) {
    std::vector<fs::path> files;
    std::error_code ec;
    const std::wstring name = base.filename().wstring();
    for (fs::directory_iterator it(base.parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code type_ec;
        if (it->is_regular_file(type_ec) && it->path().filename().wstring().starts_with(name)) files.push_back(it->path());
    }
    return files;
}

void remove_named_after(const fs::path& base) {
    if (base.empty()) return;
    for (const fs::path& file : files_named_after(base)) {
        std::error_code ec;
        fs::remove(file, ec);
    }
}

// `from`, `from.rules`, ... become `to`, `to.rules`, ...
Status move_named_after(const fs::path& from, const fs::path& to) {
    const std::wstring old_name = from.filename().wstring();
    for (const fs::path& file : files_named_after(from)) {
        const fs::path target = to.parent_path() / (to.filename().wstring() + file.filename().wstring().substr(old_name.size()));
        std::error_code ec;
        fs::rename(file, target, ec);
        if (ec) return Status(std::vector{blocking("UI.VERSION.WRITE", "The version file " + path_utf8(target) + " could not be written (" + ec.message() + ").",
                                                   path_utf8(target))});
    }
    return {};
}

Status copy_one(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    fs::copy_file(from, to, fs::copy_options::overwrite_existing, ec);
    if (!ec) return {};
    return Status(std::vector{blocking("UI.VERSION.WRITE", "Could not copy " + path_utf8(from) + " to " + path_utf8(to) + " (" + ec.message() + ").",
                                       path_utf8(to))});
}

// The saved project and its sidecars, never its autosave (that is unsaved work, not what the file holds).
Status copy_saved_project(const fs::path& project, const fs::path& version) {
    Status status = copy_one(project, version);
    if (!status.ok()) return status;
    const std::wstring name = project.filename().wstring() + L".";
    for (const fs::path& file : files_named_after(project)) {
        const std::wstring file_name = file.filename().wstring();
        if (file == project || !file_name.starts_with(name) || file_name.substr(name.size()).starts_with(L"autosave") || file_name.substr(name.size()).starts_with(L"saving")) continue;
        status = copy_one(file, fs::path(version) += file_name.substr(project.filename().wstring().size()));
        if (!status.ok()) return status;
    }
    return status;
}

Status write_version_files(VersionCapture& cap, const fs::path& version) {
    if (!cap.unsaved) return copy_saved_project(cap.project, version);
    Status status = EditorController::write_autosave_job(*cap.unsaved);
    if (!status.ok()) {
        remove_named_after(cap.staging);
        return status;
    }
    const Status moved = move_named_after(persist::autosave_path_for(cap.staging), version);
    return moved.ok() ? status : moved;
}

std::string staging_name() {
    static std::atomic<u64> next{0};
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    return ".staging-" + std::to_string(ticks) + "-" + std::to_string(next++);
}

bool is_entry_char(char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '-';
}

std::string entry_file_name(const fs::path& source) {
    std::string name = path_utf8(source.filename());
    for (char& ch : name) {
        if (!is_entry_char(ch)) ch = '_';
    }
    if (name.empty() || name.front() == '.') name.insert(0, "model");
    const std::string ext = path_utf8(path_from_utf8(name).extension());
    return name.substr(0, std::min<std::size_t>(name.size() - ext.size(), 80)) + ext;
}

bool under_root(const fs::path& file, const fs::path& root) {
    if (root.empty()) return false;
    std::error_code ec;
    const fs::path a = fs::weakly_canonical(file, ec);
    if (ec) return false;
    const fs::path b = fs::weakly_canonical(root, ec);
    if (ec) return false;
    const fs::path rel = a.lexically_relative(b);
    return !rel.empty() && *rel.begin() != "..";
}

Result<std::vector<u8>> read_bytes(const fs::path& file, u64 limit) {
    std::error_code ec;
    const auto size = fs::file_size(file, ec);
    if (ec) return refuse<std::vector<u8>>("SHARE.READ", "Could not read " + path_utf8(file) + ".", path_utf8(file));
    if (size > limit) return refuse<std::vector<u8>>("SHARE.TOO_BIG", path_utf8(file) + " is larger than a piece file can hold.", path_utf8(file));
    std::ifstream in(file, std::ios::binary);
    std::vector<u8> bytes(static_cast<std::size_t>(size));
    if (size > 0 && !in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size)))
        return refuse<std::vector<u8>>("SHARE.READ", "Could not read " + path_utf8(file) + ".", path_utf8(file));
    return bytes;
}

Status written(const fs::path& file, std::ofstream& out) {
    out.flush();
    if (out) return {};
    return Status(std::vector{blocking("SHARE.WRITE", "Could not write " + path_utf8(file) + "; check that the folder is writable and the disk has room.",
                                       path_utf8(file))});
}

Status write_bytes(const fs::path& file, std::span<const u8> bytes) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return written(file, out);
}

// Fails when the file is there already: what a file from somebody else brings never replaces anything.
Status write_new_file(const fs::path& file, std::span<const u8> bytes) {
    std::FILE* out = nullptr;
    if (_wfopen_s(&out, file.c_str(), L"wbx") == 0 && out != nullptr) {
        const bool all = std::fwrite(bytes.data(), 1, bytes.size(), out) == bytes.size();
        if (std::fclose(out) == 0 && all) return {};
        std::error_code ec;
        fs::remove(file, ec);
    }
    return Status(std::vector{blocking("SHARE.WRITE", "Could not write " + path_utf8(file) + "; check that the folder is writable and the disk has room.",
                                       path_utf8(file))});
}

// Escapes what is written through it as the body of a JSON string, exactly as Json::dump does, onto `out`.
class JsonStringBody : public std::streambuf {
public:
    explicit JsonStringBody(std::ostream& out) : out_(out) {}

protected:
    int_type overflow(int_type ch) override {
        if (traits_type::eq_int_type(ch, traits_type::eof())) return traits_type::not_eof(ch);
        const char c = traits_type::to_char_type(ch);
        if (c == '"' || c == '\\' || static_cast<unsigned char>(c) < 0x20) {
            const std::string quoted = Json(std::string(1, c)).dump();
            out_.write(quoted.data() + 1, static_cast<std::streamsize>(quoted.size() - 2));
        } else {
            out_.put(c);
        }
        return out_ ? ch : traits_type::eof();
    }

private:
    std::ostream& out_;
};

// share.json, the bytes Json::dump wrote when the recipe was a string; a kit streams in through write_kit.
void write_share_json(std::ostream& out, const ShareFile& share) {
    Json head = Json::object();
    head.set("format", Json(static_cast<double>(share.format)));
    head.set("build", Json(share.build));
    head.set("kind", Json(std::string(share.kind == ShareKind::Prefab ? "prefab" : "kit")));
    head.set("name", Json(share.name));
    const std::string head_text = head.dump();
    out.write(head_text.data(), static_cast<std::streamsize>(head_text.size() - 1));   // without its closing brace
    out << ",\"recipe\":\"";
    {
        JsonStringBody body(out);
        std::ostream   escaped(&body);
        if (share.kind == ShareKind::Kit) kits::write_kit(escaped, share.kit);
        else escaped.write(share.recipe.data(), static_cast<std::streamsize>(share.recipe.size()));
    }
    out << "\",";
    Json root = Json::object();
    Json assets = Json::array();
    for (const ShareAsset& a : share.assets) {
        Json row = Json::object();
        row.set("name", Json(a.name));
        row.set("entry", Json(a.entry));
        row.set("derived_from", Json(a.derived_from));
        row.set("scale", Json(static_cast<double>(a.origin.scale)));
        row.set("up", Json(static_cast<double>(static_cast<int>(a.origin.up))));
        assets.push(std::move(row));
    }
    root.set("assets", std::move(assets));
    Json by_reference = Json::array();
    for (const std::string& name : share.by_reference) by_reference.push(Json(name));
    root.set("by_reference", std::move(by_reference));
    const std::string tail = root.dump();
    out.write(tail.data() + 1, static_cast<std::streamsize>(tail.size() - 1));   // without its opening brace
}

struct RemovedFile {
    fs::path path;
    ~RemovedFile() {
        std::error_code ec;
        fs::remove(path, ec);
    }
};

size_t read_file_at(void* opaque, mz_uint64 offset, void* into, size_t n) {
    std::ifstream& in = *static_cast<std::ifstream*>(opaque);
    in.clear();
    in.seekg(static_cast<std::streamoff>(offset));
    in.read(static_cast<char*>(into), static_cast<std::streamsize>(n));
    return static_cast<size_t>(in.gcount());
}

// share.json is streamed to a staging file, which the zip writer reads; its text is never held in memory.
bool add_share_json(mz_zip_archive& zip, const ShareFile& share) {
    std::error_code ec;
    const RemovedFile staged{fs::temp_directory_path(ec) / ("EchoConstruct-share" + staging_name() + ".json")};
    if (ec) return false;
    {
        std::ofstream out(staged.path, std::ios::binary | std::ios::trunc);
        write_share_json(out, share);
        if (!written(staged.path, out).ok()) return false;
    }
    const auto size = fs::file_size(staged.path, ec);
    std::ifstream in(staged.path, std::ios::binary);
    if (ec || !in) return false;
    return mz_zip_writer_add_read_buf_callback(&zip, std::string(kManifestEntry).c_str(), read_file_at, &in, size, nullptr, nullptr, 0,
                                               MZ_DEFAULT_LEVEL, nullptr, 0, nullptr, 0);
}

struct ZipReader {
    mz_zip_archive zip{};
    bool           open{};
    ~ZipReader() {
        if (open) mz_zip_reader_end(&zip);
    }
};

// A stock kit's key spells its actor in hex: a person reads the kit's title, or else the stock actor's name.
std::string shown_kit_name(const kits::Kit& kit) {
    const std::optional<persistence::KitKey> key = persistence::parse_kit_key(kit.key);
    return key ? persistence::kit_shown_name(*key, &kit) : kit.title;
}

// Windows sees "Door" and "door" as one file.
std::string lower(std::string_view name) {
    std::string out(name);
    std::ranges::transform(out, out.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return out;
}

// `wanted`, or the first of `wanted_2`, `wanted_3`, ... that is not `taken` (lower case) and has nothing at `folder`/<name><ext>.
std::string free_name(const fs::path& folder, const std::string& wanted, std::string_view ext, const std::unordered_set<std::string>& taken) {
    if (!is_plain_file_name(wanted)) return wanted;   // path_inside refuses it
    std::string name = wanted;
    for (int n = 2; taken.contains(lower(name)) || path_is_taken(folder / path_from_utf8(name + std::string(ext))); ++n)
        name = wanted + "_" + std::to_string(n);
    return name;
}

bool is_manifest_folder_name(std::string_view name) {
    return name.size() == 16 && std::ranges::all_of(name, [](char ch) { return std::isxdigit(static_cast<unsigned char>(ch)) != 0; });
}

class ExtractStockCheck final : public StockContentCheck {
public:
    explicit ExtractStockCheck(fs::path corpus) : corpus_(corpus.lexically_normal()) {
        if (!corpus_.has_filename()) corpus_ = corpus_.parent_path();
    }

    Result<std::string> stock_match(std::span<const u8> bytes) const override {
        if (bytes.empty()) return std::string();
        const std::lock_guard hold(lock_);
        if (!listed_) {
            listed_ = true;
            list_extract();
        }
        if (!listing_error_.empty()) return Result<std::string>(listing_error_);
        const auto [first, last] = by_size_.equal_range(bytes.size());
        if (first == last) return std::string();
        const std::string candidate = dist::digest_hex(dist::Digest::Sha256, bytes);
        if (candidate.empty()) return refuse<std::string>("SHARE.STOCK_CHECK", "SHA-256 is unavailable from Windows CNG, so the piece's models cannot be compared with the game's files.");
        for (auto it = first; it != last; ++it) {
            StockFile& stock = it->second;
            if (stock.sha256.empty()) {
                const Result<std::vector<u8>> read = read_bytes(stock.file, kMaxEntryBytes);
                if (!read.ok()) {
                    return refuse<std::string>("SHARE.STOCK_CHECK", "A game file could not be read to compare the piece's models with it: " + path_utf8(stock.file) +
                                                                        ". Let the editor read the game's files again (Settings > Game).", path_utf8(stock.file));
                }
                stock.sha256 = dist::digest_hex(dist::Digest::Sha256, read.value());
            }
            if (stock.sha256 == candidate) return path_utf8(stock.file.lexically_relative(corpus_.parent_path()));
        }
        return std::string();
    }

private:
    struct StockFile {
        fs::path    file;
        std::string sha256;   // "" until a carried file of its size is compared
    };

    // Only sizes are listed; a game file is hashed only when a carried file has its size.
    void list_extract() const {
        std::error_code ec;
        if (corpus_.empty() || !fs::is_directory(corpus_, ec)) {
            listing_error_.push_back(blocking("SHARE.STOCK_CHECK", "The game's extracted files are missing, so the piece's models cannot be compared with them. "
                                                                   "Let the editor read the game's files (Settings > Game), then try again.", path_utf8(corpus_)));
            return;
        }
        const std::string corpus_name = path_utf8(corpus_.filename());
        try {
            for (const fs::directory_entry& manifest : fs::directory_iterator(corpus_.parent_path())) {
                const std::string name = path_utf8(manifest.path().filename());
                if (!manifest.is_directory() || (name != corpus_name && !is_manifest_folder_name(name))) continue;
                for (const fs::directory_entry& bucket : fs::directory_iterator(manifest.path())) {
                    if (!bucket.is_directory()) continue;
                    for (const fs::directory_entry& file : fs::directory_iterator(bucket.path())) {
                        if (!file.is_regular_file()) continue;
                        if (const u64 size = file.file_size(); size != 0) by_size_.emplace(size, StockFile{file.path(), {}});
                    }
                }
            }
        } catch (const fs::filesystem_error& e) {
            by_size_.clear();
            listing_error_.push_back(blocking("SHARE.STOCK_CHECK", std::string("The game's extracted files could not be listed (") + e.what() +
                                                                   "), so the piece's models cannot be compared with them.", path_utf8(corpus_)));
        }
    }

    fs::path                                        corpus_;
    mutable std::mutex                              lock_;
    mutable bool                                    listed_{};
    mutable std::vector<Diagnostic>                 listing_error_;
    mutable std::unordered_multimap<u64, StockFile> by_size_;
};

// Hard rule: never distribute game files. Every carried file is compared with the game's before it is written or taken in.
Status check_carried(const ShareFile& share, const StockContentCheck* stock, std::string_view fix) {
    if (share.files.empty() || g_mutant_share_no_stock_check) return {};
    if (stock == nullptr) {
        return Status(std::vector{blocking("SHARE.STOCK_CHECK", "The kit's models cannot be compared with the game's files, so none can be carried. "
                                                                "Let the editor read the game's files (Settings > Game), then try again.")});
    }
    for (const auto& [entry, bytes] : share.files) {
        Result<std::string> match = stock->stock_match(bytes);
        if (!match.ok()) return Status(std::vector<Diagnostic>(match.diagnostics().begin(), match.diagnostics().end()));
        if (match.value().empty()) continue;
        const auto asset = std::ranges::find(share.assets, entry, &ShareAsset::entry);
        const std::string name = asset == share.assets.end() ? entry : asset->name;
        return Status(std::vector{blocking("SHARE.STOCK_BYTES", "'" + name + "' is a copy of the game's file " + match.value() +
                                                                ", and a piece file never carries the game's files. " + std::string(fix), name)});
    }
    return {};
}

bool same_prefab(const Prefab& a, const Prefab& b) {
    return a.key == b.key && a.starter == b.starter && a.steps == b.steps &&
           std::ranges::equal(a.args, b.args, [](const PrefabArg& x, const PrefabArg& y) {
               return x.name == y.name && x.type == y.type && x.sink == y.sink && x.starter_param == y.starter_param && x.fallback == y.fallback
                      && x.fallback_event == y.fallback_event;
           });
}

std::string without_graph_rows(std::string_view rows) {
    std::string kept;
    std::size_t start = 0;
    while (start < rows.size()) {
        const std::size_t nl = rows.find('\n', start);
        const std::string_view line = rows.substr(start, nl == std::string_view::npos ? std::string_view::npos : nl + 1 - start);
        start = nl == std::string_view::npos ? rows.size() : nl + 1;
        if (!(line.starts_with("step\t") && line.find("\tgraph\t") != std::string_view::npos)) kept += line;
    }
    return kept;
}

}  // namespace

std::shared_ptr<const StockContentCheck> extract_stock_check(fs::path corpus) { return std::make_shared<const ExtractStockCheck>(std::move(corpus)); }

ShareGuard share_guard(const EditorController& c) {
    ShareGuard guard;
    if (const fs::path& corpus = c.session().corpus(); !corpus.empty()) {
        guard.game_roots.push_back(corpus);
        guard.stock = extract_stock_check(corpus);
    }
    guard.game_roots.push_back(EditorController::kits_directory());
    return guard;
}

// ── Versions ────────────────────────────────────────────────────────────────────────────────────────

std::string version_unavailable_reason(const EditorController& c) {
    if (!c.session().is_open()) return "Open a map first.";
    if (c.session().project_path().empty()) return "Save the map first: versions are kept beside the map's file.";
    return {};
}

Result<VersionCapture> capture_version(EditorController& c, std::string_view label, persist::VersionKind kind) {
    if (const std::string why = version_unavailable_reason(c); !why.empty()) return refuse<VersionCapture>("UI.VERSION.UNAVAILABLE", why);
    VersionCapture cap;
    cap.project = c.session().project_path();
    cap.label = std::string(label);
    cap.kind = kind;
    std::error_code ec;
    cap.bytes = fs::file_size(cap.project, ec);
    if (ec) cap.bytes = 0;
    std::optional<EditorController::AutosaveJob> job = c.autosave_job();
    if (!job) return cap;
    const fs::path dir = persist::versions_dir(cap.project);
    fs::create_directories(dir, ec);
    if (ec) return refuse<VersionCapture>("UI.VERSION.WRITE", "The versions folder could not be made: " + path_utf8(dir) + " (" + ec.message() + ").", path_utf8(dir));
    cap.staging = dir / staging_name();
    job->session.beside = cap.staging;
    // On restore the level data resolves against the project's own copy, so a version never mirrors it.
    job->session.copy_stage = false;
    // The material sidecar reads live controller state: written now, on this thread, beside the staged autosave.
    c.autosave_job_written(*job, Status{});
    cap.unsaved = std::move(job);
    return cap;
}

Result<std::optional<persist::VersionInfo>> write_version(VersionCapture& cap) {
    const persist::ProjectWriter writer = [&cap](const fs::path& version) { return write_version_files(cap, version); };
    Result<std::optional<persist::VersionInfo>> result = std::optional<persist::VersionInfo>{};
    if (cap.kind == persist::VersionKind::Export) {
        result = persist::save_export_version(cap.project, writer);
    } else {
        Result<persist::VersionInfo> saved = persist::save_version(cap.project, cap.label, cap.kind, writer);
        result = saved.ok() ? Result<std::optional<persist::VersionInfo>>(std::optional(std::move(saved.value())))
                            : forward<std::optional<persist::VersionInfo>>(saved);
    }
    remove_named_after(cap.staging);
    return result;
}

Status keep_as_version(const fs::path& project, std::string_view label) {
    const Result<persist::VersionInfo> kept =
        persist::save_version(project, label, persist::VersionKind::Manual, [&project](const fs::path& version) { return copy_saved_project(project, version); });
    return Status(std::vector<Diagnostic>(kept.diagnostics().begin(), kept.diagnostics().end()));
}

Status restore_project_version(EditorController& c, const fs::path& version) {
    Result<VersionCapture> cap = capture_version(c, persist::kBeforeRestoreLabel, persist::VersionKind::BeforeRestore);
    if (!cap.ok()) return Status(std::vector<Diagnostic>(cap.diagnostics().begin(), cap.diagnostics().end()));
    VersionCapture& capture = cap.value();
    const fs::path project = capture.project;
    Status status = persist::restore_version(
        project, version, [&capture](const fs::path& v) { return write_version_files(capture, v); },
        [&c, &project](const fs::path& v) { return c.recover_autosave(v, project); });
    remove_named_after(capture.staging);
    if (status.ok()) {
        status.add(info("UI.VERSION.RESTORED", "Restored the version. Your work before it is kept as the version \"Before restore\"; "
                                               "Save to make this the project."));
    }
    return status;
}

// ── Share files ─────────────────────────────────────────────────────────────────────────────────────

bool safe_share_entry(std::string_view entry) {
    if (!entry.starts_with(kAssetPrefix) || entry.size() > 200) return false;
    return is_plain_relative_path(entry) && std::ranges::all_of(entry, [](char ch) { return ch == '/' || is_entry_char(ch); });
}

Result<std::vector<u8>> write_share_file(const ShareFile& share, const StockContentCheck* stock) {
    if (share.format != kShareFormat) return refuse<std::vector<u8>>("SHARE.FORMAT", "Only piece file format " + std::to_string(kShareFormat) + " can be written.");
    if (share.kind == ShareKind::Prefab && (!share.assets.empty() || !share.files.empty()))
        return refuse<std::vector<u8>>("SHARE.FORMAT", "A saved object file carries no model: its rows name the game's graphs by key.");
    u64 total = 0;
    std::set<std::string, std::less<>> entries;
    for (const ShareAsset& a : share.assets) {
        if (!is_plain_file_name(a.name))
            return refuse<std::vector<u8>>("SHARE.NAME", "The model '" + a.name + "' has a name that cannot be a file name, so nobody could open the piece file. Rename it, then try again.", a.name);
        // Never distribute game files: an asset made from the game's own ships by reference, not as bytes.
        if (!a.derived_from.empty())
            return refuse<std::vector<u8>>("SHARE.GAME_ASSET", "'" + a.name + "' was made from the game's " + a.derived_from +
                                                                   "; a piece file names it by reference and never carries it.", a.name);
        const auto bytes = share.files.find(a.entry);
        if (!safe_share_entry(a.entry) || bytes == share.files.end() || !entries.insert(a.entry).second)
            return refuse<std::vector<u8>>("SHARE.FORMAT", "'" + a.name + "' has no file of its own in this kit.", a.name);
        if (bytes->second.size() > kMaxEntryBytes) return refuse<std::vector<u8>>("SHARE.TOO_BIG", "'" + a.name + "' is larger than 64 MB.", a.name);
        total += bytes->second.size();
    }
    if (entries.size() != share.files.size()) return refuse<std::vector<u8>>("SHARE.FORMAT", "The piece file holds a file no asset names.");
    if (total > kMaxTotalBytes) return refuse<std::vector<u8>>("SHARE.TOO_BIG", "This piece's models add up to more than 256 MB.");
    const Status own_bytes = check_carried(share, stock, "Leave it out of the piece's models: the kit names the game's objects by key, and everyone who opens it has them already.");
    if (!own_bytes.ok()) return std::vector<Diagnostic>(own_bytes.diagnostics().begin(), own_bytes.diagnostics().end());

    mz_zip_archive zip{};
    if (!mz_zip_writer_init_heap(&zip, 0, static_cast<size_t>(total / 2 + 4096))) return refuse<std::vector<u8>>("SHARE.WRITE", "The zip writer could not start.");
    bool ok = add_share_json(zip, share);
    for (const auto& [entry, bytes] : share.files) ok = ok && mz_zip_writer_add_mem(&zip, entry.c_str(), bytes.data(), bytes.size(), MZ_DEFAULT_LEVEL);
    void*  archive = nullptr;
    size_t archive_size = 0;
    if (!ok || !mz_zip_writer_finalize_heap_archive(&zip, &archive, &archive_size)) {
        mz_zip_writer_end(&zip);
        return refuse<std::vector<u8>>("SHARE.WRITE", "The zip writer could not finish the piece file.");
    }
    const auto* first = static_cast<const u8*>(archive);
    std::vector<u8> out(first, first + archive_size);
    mz_free(archive);
    mz_zip_writer_end(&zip);
    return out;
}

Result<ShareFile> read_share_file(std::span<const u8> bytes) {
    if (bytes.size() > kMaxTotalBytes) return refuse<ShareFile>("SHARE.TOO_BIG", "This piece file is larger than 256 MB.");
    ZipReader reader;
    if (bytes.empty() || !mz_zip_reader_init_mem(&reader.zip, bytes.data(), bytes.size(), 0))
        return refuse<ShareFile>("SHARE.FORMAT", "This is not a readable piece file (.eckit is a zip).");
    reader.open = true;
    const mz_uint count = mz_zip_reader_get_num_files(&reader.zip);
    if (count > kMaxEntries) return refuse<ShareFile>("SHARE.TOO_BIG", "This piece file holds " + std::to_string(count) + " files; at most 1024 are allowed.");

    // Every name and size is checked before anything is extracted.
    std::map<std::string, std::pair<mz_uint, std::size_t>, std::less<>> listed;
    u64 total = 0;
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat stat{};
        if (!mz_zip_reader_file_stat(&reader.zip, i, &stat)) return refuse<ShareFile>("SHARE.FORMAT", "An entry of this piece file cannot be read.");
        const std::string name = stat.m_filename;
        if (name != kManifestEntry && !safe_share_entry(name)) return refuse<ShareFile>("SHARE.UNSAFE", "This piece file holds an entry it may not hold: '" + name + "'.", name);
        if (stat.m_is_directory || stat.m_is_encrypted || !stat.m_is_supported) return refuse<ShareFile>("SHARE.FORMAT", "'" + name + "' in this piece file is not a plain file.", name);
        if (stat.m_uncomp_size > kMaxEntryBytes) return refuse<ShareFile>("SHARE.TOO_BIG", "'" + name + "' is larger than 64 MB.", name);
        if (stat.m_uncomp_size > kRatioCheckFloor && stat.m_uncomp_size > stat.m_comp_size * kBombRatio)
            return refuse<ShareFile>("SHARE.TOO_BIG", "'" + name + "' unpacks to more than 200 times its packed size.", name);
        total += stat.m_uncomp_size;
        if (total > kMaxTotalBytes) return refuse<ShareFile>("SHARE.TOO_BIG", "This piece file unpacks to more than 256 MB.", name);
        if (!listed.emplace(name, std::pair{i, static_cast<std::size_t>(stat.m_uncomp_size)}).second)
            return refuse<ShareFile>("SHARE.UNSAFE", "This piece file holds '" + name + "' twice.", name);
    }
    const auto extract = [&reader](const std::pair<mz_uint, std::size_t>& at, std::vector<u8>& out) {
        out.resize(at.second);
        return at.second == 0 || mz_zip_reader_extract_to_mem(&reader.zip, at.first, out.data(), out.size(), 0);
    };
    const auto manifest_at = listed.find(kManifestEntry);
    if (manifest_at == listed.end()) return refuse<ShareFile>("SHARE.FORMAT", "This piece file has no share.json.");
    std::vector<u8> manifest_bytes;
    if (!extract(manifest_at->second, manifest_bytes)) return refuse<ShareFile>("SHARE.FORMAT", "share.json cannot be unpacked.");
    std::string error;
    const std::optional<Json> root = Json::parse(std::string_view(reinterpret_cast<const char*>(manifest_bytes.data()), manifest_bytes.size()), &error);
    if (!root || !root->is_object()) return refuse<ShareFile>("SHARE.FORMAT", "share.json does not read (" + error + ").");

    ShareFile share;
    const double format = (*root)["format"].as_number(0);
    share.build = (*root)["build"].as_string();
    if (format > kShareFormat) {
        return refuse<ShareFile>("SHARE.NEWER", "This piece file was made by a newer EchoConstruct (" + (share.build.empty() ? std::string("unknown build") : share.build) +
                                                    "). Update EchoConstruct to open it.");
    }
    const std::string kind = (*root)["kind"].as_string();
    if (format < 1 || (kind != "kit" && kind != "prefab")) return refuse<ShareFile>("SHARE.FORMAT", "This piece file does not say what it holds.");
    share.kind = kind == "prefab" ? ShareKind::Prefab : ShareKind::Kit;
    share.format = static_cast<u32>(format);
    share.name = (*root)["name"].as_string();
    const Json& assets = (*root)["assets"];
    for (std::size_t i = 0; i < assets.size(); ++i) {
        const Json& row = assets[i];
        ShareAsset a;
        a.name = row["name"].as_string();
        a.entry = row["entry"].as_string();
        a.derived_from = row["derived_from"].as_string();
        a.origin.scale = static_cast<f32>(row["scale"].as_number(1));
        a.origin.up = row["up"].as_number(0) == static_cast<double>(importers::UpAxis::Y) ? importers::UpAxis::Y : importers::UpAxis::Z;
        if (!is_plain_file_name(a.name))
            return refuse<ShareFile>("SHARE.UNSAFE", "A model in this piece file is named '" + a.name + "', which cannot be a file name, so the file is not opened.", a.name);
        if (!std::isfinite(a.origin.scale) || a.origin.scale <= 0.f)
            return refuse<ShareFile>("SHARE.FORMAT", "The size of '" + a.name + "' in this piece file is not a number above 0.", a.name);
        if (!safe_share_entry(a.entry) || !importers::is_model_file(path_from_utf8(a.entry))) return refuse<ShareFile>("SHARE.UNSAFE", "An asset of this piece file names a file it may not: '" + a.entry + "'.", a.entry);
        if (!a.derived_from.empty())
            return refuse<ShareFile>("SHARE.GAME_ASSET", "This piece file carries '" + a.name + "', made from the game's files; it is not opened.", a.name);
        // One file per model, so a small file cannot write one big entry to disk a thousand times.
        if (share.files.contains(a.entry)) return refuse<ShareFile>("SHARE.UNSAFE", "Two models of this piece file name the same file: '" + a.entry + "'.", a.entry);
        const auto at = listed.find(a.entry);
        if (at == listed.end()) return refuse<ShareFile>("SHARE.FORMAT", "'" + a.name + "' names a file this piece file does not hold.", a.name);
        if (!extract(at->second, share.files[a.entry])) return refuse<ShareFile>("SHARE.FORMAT", "'" + a.entry + "' cannot be unpacked.", a.entry);
        share.assets.push_back(std::move(a));
    }
    if (share.kind == ShareKind::Prefab && !share.assets.empty()) return refuse<ShareFile>("SHARE.FORMAT", "A saved object file carries no model, but this one does.");
    const Json& by_reference = (*root)["by_reference"];
    for (std::size_t i = 0; i < by_reference.size(); ++i) share.by_reference.push_back(by_reference[i].as_string());
    if (share.kind == ShareKind::Prefab) {
        share.recipe = (*root)["recipe"].as_string();
        return share;
    }
    Result<kits::Kit> kit = kits::parse_kit((*root)["recipe"].as_string());
    if (!kit.has_value()) return refuse<ShareFile>("SHARE.FORMAT", "The kit in this piece file does not read as a piece: a piece names the game's objects by key only.");
    share.kit = std::move(kit.value());
    if (!is_plain_file_name(share.kit.key))
        return refuse<ShareFile>("SHARE.UNSAFE", "The piece in this file is named '" + share.kit.key + "', which cannot be a file name, so it is not opened.", share.kit.key);
    return share;
}

Result<ShareFile> export_kit_file(const fs::path& kits_dir, const ImportSources& sources, std::string_view key,
                                  std::span<const std::string> imports, const ShareGuard& guard, const fs::path& out) {
    ShareFile share;
    share.build = importers::running_build_identity();
    bool found = false;
    for (Result<kits::Kit>& kit : kits::read_kits(kits_dir)) {
        if (kit.has_value() && kit.value().key == key) {
            share.name = kit.value().title.empty() ? kit.value().key : kit.value().title;
            share.kit = std::move(kit.value());
            found = true;
            break;
        }
    }
    if (!found) return refuse<ShareFile>("SHARE.KIT_UNKNOWN", "There is no piece named '" + std::string(key) + "'.", std::string(key));

    for (const std::string& name : imports) {
        const auto source = std::ranges::find(sources, name, &ImportSource::name);
        if (source == sources.end()) return refuse<ShareFile>("SHARE.IMPORT_UNKNOWN", "This project has no imported model named '" + name + "'.", name);
        if (!source->origin.not_chosen.empty())
            return refuse<ShareFile>("SHARE.NOT_CHOSEN", "The file of '" + name + "' (" + path_utf8(source->origin.not_chosen.filename())
                                                             + ") was not read: you have not chosen it on this PC. Find it in Library > Mine first.", name);
        const bool game_file = std::ranges::any_of(guard.game_roots, [&](const fs::path& root) { return under_root(source->origin.file, root); });
        if (game_file) {
            share.by_reference.push_back(name + " (made from the game's files: each user's own game data supplies it)");
            continue;
        }
        Result<std::vector<u8>> bytes = read_bytes(source->origin.file, kMaxEntryBytes);
        if (!bytes.ok()) return forward<ShareFile>(bytes);
        ShareAsset asset;
        asset.name = name;
        asset.entry = std::string(kAssetPrefix) + std::to_string(share.assets.size()) + "/" + entry_file_name(source->origin.file);
        asset.origin = source->origin;
        share.files[asset.entry] = std::move(bytes.value());
        share.assets.push_back(std::move(asset));
    }
    Result<std::vector<u8>> packed = write_share_file(share, guard.stock.get());
    if (!packed.ok()) return forward<ShareFile>(packed);
    const Status written = write_bytes(out, packed.value());
    if (!written.ok()) return std::vector<Diagnostic>(written.diagnostics().begin(), written.diagnostics().end());
    return share;
}

Result<ShareFile> export_kit_file(const EditorController& c, std::string_view key, std::span<const std::string> imports, const ShareGuard& guard,
                                  const fs::path& out) {
    return export_kit_file(EditorController::kits_directory(), c.import_sources(), key, imports, guard, out);
}

Status write_kit_file(const kits::Kit& kit, const fs::path& out) {
    ShareFile share;
    share.build = importers::running_build_identity();
    share.name = kit.title;
    share.kit = kit;
    const Result<std::vector<u8>> packed = write_share_file(share, nullptr);   // it carries no file to compare with the game's
    if (!packed.ok()) return Status(std::vector<Diagnostic>(packed.diagnostics().begin(), packed.diagnostics().end()));
    return write_bytes(out, packed.value());
}

Result<ShareFile> export_prefab_file(std::string_view key, const fs::path& out) {
    std::string why;
    const PrefabLibrary* library = prefab_library(&why);
    if (library == nullptr) return refuse<ShareFile>("SHARE.PREFAB_UNKNOWN", "The saved objects did not load: " + why);
    const Prefab* prefab = library->find(key);
    std::string rows = prefab == nullptr ? std::string() : prefab_rows(key);
    if (rows.empty()) return refuse<ShareFile>("SHARE.PREFAB_UNKNOWN", "There is no saved object named '" + std::string(key) + "'.", std::string(key));
    if (g_mutant_share_prefab_drops_ref) rows = without_graph_rows(rows);
    // The file is the rows alone, so they must read back as the whole prefab: every step, setting and the graph it names.
    const script::StarterLibrary* starters = gamemode::mode_starter_library(nullptr);
    const Result<PrefabLibrary> reread = starters == nullptr ? Result<PrefabLibrary>(std::vector{blocking("UI.PREFAB.UNAVAILABLE", "The starter graphs did not load.")})
                                                             : parse_prefabs(rows, *starters);
    if (!reread.has_value() || reread.value().prefabs.size() != 1 || !reread.value().problems.empty() || !same_prefab(reread.value().prefabs.front(), *prefab)) {
        return refuse<ShareFile>("SHARE.PREFAB_INCOMPLETE", "A saved object file of '" + prefab->key + "' would not hold all of it (its steps, settings and the graph it "
                                                            "names), so none is written. Check templates/prefabs/prefabs.tsv for that prefab's rows.", prefab->key);
    }
    ShareFile share;
    share.kind = ShareKind::Prefab;
    share.build = importers::running_build_identity();
    share.name = prefab->title.empty() ? prefab->key : prefab->title;
    share.recipe = std::move(rows);
    Result<std::vector<u8>> packed = write_share_file(share, nullptr);
    if (!packed.ok()) return forward<ShareFile>(packed);
    const Status written = write_bytes(out, packed.value());
    if (!written.ok()) return std::vector<Diagnostic>(written.diagnostics().begin(), written.diagnostics().end());
    return share;
}

Result<ShareImported> register_share_assets(const fs::path& project, const ImportSources& existing, const ShareFile& share) {
    ShareImported imported;
    std::unordered_set<std::string> taken;
    for (const ImportSource& s : existing) taken.insert(lower(s.name));
    const std::optional<fs::path> imports = path_inside(project.parent_path(), "imports");
    if (!imports && !share.assets.empty())
        return refuse<ShareImported>("SHARE.WRITE", "The imports folder beside your project leads to another place, so nothing was added. Make it a normal folder, then try again.",
                                     path_utf8(project.parent_path() / "imports"));
    ImportSources merged = existing;
    std::vector<fs::path> unpacked;   // each new folder, then the file in it
    const auto undo_unpack = [&unpacked] {
        for (auto path = unpacked.rbegin(); path != unpacked.rend(); ++path) {
            std::error_code ec;
            fs::remove(*path, ec);
        }
    };
    for (const ShareAsset& a : share.assets) {
        const std::string name = free_name(*imports, a.name, {}, taken);
        taken.insert(lower(name));
        if (name != a.name) {
            imported.notes.push_back(info("SHARE.RENAMED", "'" + a.name + "' is already used in this project, so the piece's copy is '" + name + "'.", name));
        }
        std::error_code ec;
        fs::create_directory(*imports, ec);
        const std::optional<fs::path> dir = path_inside(*imports, name);
        const bool made = dir && fs::create_directory(*dir, ec);   // false when it is there already
        if (made) unpacked.push_back(*dir);
        const std::optional<fs::path> inside = made ? path_inside(*dir, std::string_view(a.entry).substr(a.entry.rfind('/') + 1)) : std::nullopt;
        const auto bytes = share.files.find(a.entry);
        const Status written = !inside || bytes == share.files.end()
                                   ? Status(std::vector{blocking("SHARE.WRITE", "The model '" + name + "' could not be written into " + path_utf8(*imports) + ".", name)})
                                   : write_new_file(*inside, bytes->second);
        if (!written.ok()) {
            undo_unpack();
            return std::vector<Diagnostic>(written.diagnostics().begin(), written.diagnostics().end());
        }
        const fs::path& file = *inside;
        unpacked.push_back(file);
        ImportSource record;
        record.name = name;
        record.origin = a.origin;
        record.origin.file = file;
        if (std::optional<SourceStamp> stamp = stamp_source(file)) record.origin.stamp = *stamp;
        merged.push_back(std::move(record));
        imported.imports.push_back(name);
    }
    for (const std::string& name : share.by_reference) {
        imported.notes.push_back(info("SHARE.BY_REFERENCE", "Not carried in the piece file: " + name + ".", name));
    }
    if (!g_mutant_share_copy_only && !share.assets.empty() && !write_import_sources(project, merged)) {
        undo_unpack();
        return refuse<ShareImported>("SHARE.WRITE", "The project's model list could not be written to " + path_utf8(import_sources_path(project)) + ".",
                                     path_utf8(import_sources_path(project)));
    }
    return imported;
}

Result<std::string> install_kit(const fs::path& kits_dir, kits::Kit kit) {
    const std::string shown = shown_kit_name(kit);   // before the rename, which no longer spells the stock form
    // The next free number for a key in use, so an installed kit is never replaced.
    std::unordered_set<std::string> keys{"frames", "singletons"};   // the editor's own tables in that folder
    for (const Result<kits::Kit>& k : kits::read_kits(kits_dir)) {
        if (k.has_value()) keys.insert(lower(k.value().key));
    }
    kit.key = free_name(kits_dir, kit.key, kKitExtension, keys);
    std::ostringstream text;
    kits::write_kit(text, kit);
    const std::string             rows = std::move(text).str();
    const std::optional<fs::path> file = is_plain_file_name(kit.key) ? path_inside(kits_dir, kit.key + std::string(kKitExtension)) : std::nullopt;
    // Named by the kit, not by write_new_file: the file name of a stock kit spells its hex key.
    if (!file || !write_new_file(*file, std::span(reinterpret_cast<const u8*>(rows.data()), rows.size())).ok())
        return refuse<std::string>("SHARE.WRITE", "Could not install the piece '" + shown + "' into " + path_utf8(kits_dir) +
                                                      "; check that the folder is writable and the disk has room.", kit.key);
    return kit.key;
}

Result<ShareImported> import_share_file(EditorController& c, const fs::path& file) {
    Result<std::vector<u8>> bytes = read_bytes(file, kMaxTotalBytes);
    if (!bytes.ok()) return forward<ShareImported>(bytes);
    Result<ShareFile> share = read_share_file(bytes.value());
    if (!share.ok()) return forward<ShareImported>(share);
    if (share.value().kind == ShareKind::Prefab) {
        Result<std::string> installed = install_prefab_rows(share.value().recipe);
        if (!installed.ok()) return forward<ShareImported>(installed);
        ShareImported imported;
        imported.kind = ShareKind::Prefab;
        imported.prefab_key = std::move(installed.value());
        return imported;
    }
    if (!c.session().corpus().empty()) {
        const Status own_bytes = check_carried(share.value(), extract_stock_check(c.session().corpus()).get(),
                                               "It is not added. Ask whoever made the piece file to export it again without that model.");
        if (!own_bytes.ok()) return std::vector<Diagnostic>(own_bytes.diagnostics().begin(), own_bytes.diagnostics().end());
    }
    const fs::path project = c.session().project_path();
    if (!c.session().is_open() || project.empty()) return refuse<ShareImported>("SHARE.UNSAVED", "Save the map first: a piece's models are kept beside it.");
    if (c.session().dirty() || c.labels_dirty())
        return refuse<ShareImported>("SHARE.UNSAVED", "Save the map first: adding a piece file reopens the map to take its models in.");
    Result<ShareImported> imported = register_share_assets(project, c.import_sources(), share.value());
    if (!imported.ok()) return imported;
    const kits::Kit&          kit = share.value().kit;
    const Result<std::string> installed = install_kit(kits_save_dir(), kit);
    if (!installed.ok()) return forward<ShareImported>(installed);
    imported.value().kit_key = installed.value();
    if (installed.value() != kit.key) {
        imported.value().notes.push_back(info("SHARE.KIT_RENAMED", "'" + shown_kit_name(kit) + "' is added as a second piece: a piece with the same name is already installed, and it is kept.",
                                              installed.value()));
    }
    if (!imported.value().imports.empty()) {
        const Status reopened = c.open_project(project);
        if (!reopened.ok()) return std::vector<Diagnostic>(reopened.diagnostics().begin(), reopened.diagnostics().end());
    }
    return imported;
}

}  // namespace echo::ui

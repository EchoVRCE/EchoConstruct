#include <echo/distribution/stock_index.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include <echo/distribution/install_detect.hpp>
#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/nevrmap_format.hpp>
#include <echo/distribution/play.hpp>
#include <echo/foundation/file_chunks.hpp>
#include <echo/platform/platform.hpp>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")

namespace echo::dist {

namespace fs = std::filesystem;

struct StockIndex::ShaCache {
    std::mutex                                          lock;
    std::array<std::unordered_map<Key, std::string, KeyHash>, 2> sha256;   // of the corpus file, per manifest slot
    std::unordered_map<u64, std::vector<Sha256>>                  by_type;
    std::once_flag                                                hashes_once;
    std::unique_ptr<const Result<StockHashes>>                    hashes;
    std::shared_ptr<HashProgress>                                 progress = std::make_shared<HashProgress>();
};

namespace {

Diagnostic refusal(std::string_view code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, std::string(code), std::move(message), std::move(subject), {}};
}

constexpr std::string_view kArchiveType = "carchiveresourceWin10";
constexpr std::string_view kRosterFile = "level_roster.tsv";
constexpr std::string_view kRolesFile = "level_session_roles.tsv";

// The five levels a session keeps loaded from start to exit (D2c section 10.3).
constexpr std::array<std::string_view, 5> kSessionLevels{"r14_glb_global_root", "r14_glb_global_mp", "r14_glb_global_tutorial",
                                                         "mnu_master", "mnu_master_mp_ingame"};

std::optional<u64> parse_hex(std::string_view text) {
    if (text.starts_with("0x") || text.starts_with("0X")) text.remove_prefix(2);
    if (text.empty() || text.size() > 16) return std::nullopt;
    u64 value = 0;
    for (char c : text) {
        const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (digit < 0) return std::nullopt;
        value = value << 4 | static_cast<u64>(digit);
    }
    return value;
}

std::vector<std::string_view> split_tabs(std::string_view line) {
    std::vector<std::string_view> cells;
    for (std::size_t at = 0;;) {
        const std::size_t tab = line.find('\t', at);
        cells.push_back(line.substr(at, tab == std::string_view::npos ? std::string_view::npos : tab - at));
        if (tab == std::string_view::npos) return cells;
        at = tab + 1;
    }
}

// The data rows of a registry TSV: '#' lines are skipped, and so is a first other line starting
// with the header's first column (level_roster.tsv keeps its header in a '#' line instead).
Result<std::vector<std::string>> tsv_rows(const fs::path& file, std::string_view first_column) {
    const Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file);
    if (!bytes.has_value()) {
        return std::vector{refusal(export_codes::kNoRoster, "The editor's level table " + echo::path_utf8(file.filename()) + " is missing; reinstall the editor.", echo::path_utf8(file))};
    }
    const std::string_view text(reinterpret_cast<const char*>(bytes.value().data()), bytes.value().size());
    std::vector<std::string> rows;
    bool                     first_row = true;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t eol = std::min(text.find('\n', at), text.size());
        std::string line(text.substr(at, eol - at));
        at = eol + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        if (std::exchange(first_row, false) && line.starts_with(first_column) && line[first_column.size()] == '\t') continue;
        rows.push_back(std::move(line));
    }
    return rows;
}

fs::path& configured_registry_dir() {
    static fs::path dir;
    return dir;
}

fs::path default_registry_dir() {
    const fs::path found = registry_dir();
    if (!found.empty()) return found;
    wchar_t module[MAX_PATH];
    const DWORD length = GetModuleFileNameW(nullptr, module, MAX_PATH);
    return fs::path(std::wstring(module, length)).parent_path();
}

}  // namespace

// u32 dependency count, 8-byte dependencies, u32 entry count, then 16-byte (type, name) entries.
std::optional<std::vector<std::pair<u64, u64>>> load_list_entries(std::span<const u8> bytes) {
    std::size_t at = 0;
    const auto u32_at = [&](u32& out) {
        if (bytes.size() - at < 4) return false;
        std::memcpy(&out, bytes.data() + at, 4);
        at += 4;
        return true;
    };
    u32 dependencies = 0, count = 0;
    if (!u32_at(dependencies) || u64{dependencies} * 8 > bytes.size() - at) return std::nullopt;
    at += std::size_t{dependencies} * 8;
    if (!u32_at(count) || u64{count} * 16 > bytes.size() - at) return std::nullopt;
    std::vector<std::pair<u64, u64>> entries(count);
    for (auto& [type, name] : entries) {
        std::memcpy(&type, bytes.data() + at, 8);
        std::memcpy(&name, bytes.data() + at + 8, 8);
        at += 16;
    }
    return entries;
}

namespace {

// An extract file or folder stem: "0x<HEX>" is the raw hash, anything else is a name.
std::optional<u64> stem_key(std::string_view stem) {
    if (stem.starts_with("0x") || stem.starts_with("0X")) return parse_hex(stem);
    if (stem.empty()) return std::nullopt;
    return static_cast<u64>(rad_hash(stem));
}

std::optional<Sha256> sha256_of(std::span<const u8> bytes) {
    const std::string hex = digest_hex(Digest::Sha256, bytes);
    if (hex.size() != 64) return std::nullopt;
    Sha256 out{};
    for (std::size_t i = 0; i < out.size(); ++i) {
        const std::optional<u64> byte = parse_hex(std::string_view(hex).substr(i * 2, 2));
        if (!byte) return std::nullopt;
        out[i] = static_cast<u8>(*byte);
    }
    return out;
}

// level_roster.tsv: level hash -> parent hash (0 for the root). Empty on success.
std::vector<Diagnostic> read_roster(const fs::path& registry_dir, std::unordered_map<u64, u64>& parents) {
    Result<std::vector<std::string>> roster = tsv_rows(registry_dir / kRosterFile, "self_hash");
    if (!roster.has_value()) return std::vector<Diagnostic>(roster.diagnostics().begin(), roster.diagnostics().end());
    for (const std::string& line : roster.value()) {
        const std::vector<std::string_view> cells = split_tabs(line);   // self_hash name parent_hash parent_name ...
        const std::optional<u64> self = cells.size() >= 3 ? parse_hex(cells[0]) : std::nullopt;
        const std::optional<u64> parent = cells.size() >= 3 && !cells[2].empty() ? parse_hex(cells[2]) : std::optional<u64>(0);
        if (!self || !parent || static_cast<u64>(rad_hash(cells[1])) != *self) {
            return std::vector{refusal(export_codes::kNoRoster, "The editor's level roster has a damaged row; reinstall the editor.", line)};
        }
        parents[*self] = *parent;
    }
    return {};
}

}  // namespace

void use_registry_dir(fs::path dir) { configured_registry_dir() = std::move(dir); }

fs::path registry_dir() {
    wchar_t module[MAX_PATH];
    const DWORD length = GetModuleFileNameW(nullptr, module, MAX_PATH);
    const fs::path exe_dir = fs::path(std::wstring(module, length)).parent_path();
    std::error_code ec;
    for (const fs::path& dir : {configured_registry_dir(), exe_dir, exe_dir.parent_path() / "registry"}) {
        if (!dir.empty() && fs::is_regular_file(dir / kRosterFile, ec)) return dir;
    }
    return {};
}

namespace {

const Result<std::unordered_map<u64, levels::StockRole>>& stock_roles() {
    static const Result<std::unordered_map<u64, levels::StockRole>> roles = []() -> Result<std::unordered_map<u64, levels::StockRole>> {
        Result<std::vector<std::string>> rows = tsv_rows(default_registry_dir() / kRolesFile, levels::kRolesColumns[0]);
        if (!rows.has_value()) return std::vector<Diagnostic>(rows.diagnostics().begin(), rows.diagnostics().end());
        std::unordered_map<u64, levels::StockRole> out;
        for (const std::string& line : rows.value()) {
            const std::vector<std::string_view>    cells = split_tabs(line);
            const std::optional<u64>               row = cells.size() >= 4 ? parse_hex(cells[0]) : std::nullopt;
            const std::optional<levels::StockRole> role = cells.size() >= 4 ? levels::parse_role(cells[2]) : std::nullopt;
            if (row && role && static_cast<u64>(rad_hash(cells[1])) == *row) out[*row] = *role;
        }
        return out;
    }();
    return roles;
}

}  // namespace

std::optional<levels::Scope> stock_level_scope(std::string_view name) {
    const Result<std::optional<levels::StockRole>> role = stock_level_role(static_cast<u64>(rad_hash(name)));
    if (!role.has_value() || !role.value()) return std::nullopt;
    return levels::replacement_scope(*role.value());
}

Result<std::optional<levels::StockRole>> stock_level_role(u64 hash) {
    const Result<std::unordered_map<u64, levels::StockRole>>& roles = stock_roles();
    if (!roles.has_value()) return std::vector<Diagnostic>(roles.diagnostics().begin(), roles.diagnostics().end());
    const auto it = roles.value().find(hash);
    return it == roles.value().end() ? std::nullopt : std::optional(it->second);
}

std::vector<std::string> stock_level_companions(std::string_view name) {
    static const std::unordered_multimap<u64, std::string> sublevels = [] {
        std::unordered_multimap<u64, std::string> out;
        Result<std::vector<std::string>>          roles = tsv_rows(default_registry_dir() / kRolesFile, levels::kRolesColumns[0]);
        if (!roles.has_value()) return out;
        for (const std::string& line : roles.value()) {
            const std::vector<std::string_view>    cells = split_tabs(line);
            const std::optional<u64>               hash = cells.size() >= 4 ? parse_hex(cells[0]) : std::nullopt;
            const std::optional<levels::StockRole> role = cells.size() >= 4 ? levels::parse_role(cells[2]) : std::nullopt;
            const std::optional<u64>               loader = cells.size() >= 5 ? parse_hex(cells[4]) : std::nullopt;
            if (hash && loader && role == levels::StockRole::SubLevel && static_cast<u64>(rad_hash(cells[1])) == *hash) {
                out.emplace(*loader, std::string(cells[1]));
            }
        }
        return out;
    }();
    std::vector<std::string> out;
    const auto [first, last] = sublevels.equal_range(static_cast<u64>(rad_hash(name)));
    for (auto it = first; it != last; ++it) out.push_back(it->second);
    std::sort(out.begin(), out.end());
    return out;
}

std::optional<std::string> stock_level_name(u64 hash) {
    static const std::unordered_map<u64, std::string> names = [] {
        std::unordered_map<u64, std::string> out;
        Result<std::vector<std::string>>     roles = tsv_rows(default_registry_dir() / kRolesFile, levels::kRolesColumns[0]);
        if (!roles.has_value()) return out;
        for (const std::string& line : roles.value()) {
            const std::vector<std::string_view> cells = split_tabs(line);
            const std::optional<u64>            row = cells.size() >= 2 ? parse_hex(cells[0]) : std::nullopt;
            if (row && static_cast<u64>(rad_hash(cells[1])) == *row) out.emplace(*row, std::string(cells[1]));
        }
        return out;
    }();
    const auto it = names.find(hash);
    if (it == names.end()) return std::nullopt;
    return it->second;
}

std::optional<std::string> stock_level_loader(std::string_view name) {
    static const std::unordered_map<u64, std::string> loaders = [] {
        std::unordered_map<u64, std::string> names;
        std::unordered_map<u64, u64>         loader_of;
        Result<std::vector<std::string>>     roles = tsv_rows(default_registry_dir() / kRolesFile, levels::kRolesColumns[0]);
        if (!roles.has_value()) return names;
        for (const std::string& line : roles.value()) {
            const std::vector<std::string_view>    cells = split_tabs(line);
            const std::optional<u64>               hash = cells.size() >= 4 ? parse_hex(cells[0]) : std::nullopt;
            const std::optional<levels::StockRole> role = cells.size() >= 4 ? levels::parse_role(cells[2]) : std::nullopt;
            const std::optional<u64>               parent = cells.size() >= 4 ? parse_hex(cells[3]) : std::nullopt;
            const std::optional<u64>               loader = cells.size() >= 5 ? parse_hex(cells[4]) : std::nullopt;
            if (!hash || static_cast<u64>(rad_hash(cells[1])) != *hash) continue;
            names.emplace(*hash, std::string(cells[1]));
            if (role == levels::StockRole::SubLevel && parent && loader && *loader != *parent) loader_of.emplace(*hash, *loader);
        }
        std::unordered_map<u64, std::string> out;
        for (const auto& [level, loader] : loader_of) {
            if (const auto it = names.find(loader); it != names.end()) out.emplace(level, it->second);
        }
        return out;
    }();
    const auto it = loaders.find(static_cast<u64>(rad_hash(name)));
    return it == loaders.end() ? std::nullopt : std::optional(it->second);
}

Result<StockIndex> StockIndex::load(const fs::path& install_root, const fs::path& corpus) {
    return load(install_root, corpus, default_registry_dir());
}

namespace {

fs::path manifest_folder(const fs::path& extract, u64 manifest) {
    char name[17];
    std::snprintf(name, sizeof name, "%016llx", static_cast<unsigned long long>(manifest));
    return extract / name;
}

Diagnostic layout_refusal(const fs::path& corpus) {
    return refusal(export_codes::kNoInstall,
                   "Echo VR was not found on this PC, and the editor's copy of the game's files is not laid out as Settings > Game writes it "
                   "(the game's main data folder inside its extract folder), so the editor cannot tell which files the game already ships.",
                   echo::path_utf8(corpus));
}

// Every manifest and bucket folder with its last write time: adding, removing or renaming a file changes it.
u64 extract_fingerprint(const fs::path& extract) {
    u64        h   = 0xcbf29ce484222325ULL;
    const auto mix = [&h](const fs::path& folder, fs::file_time_type stamp) {
        h = (h ^ std::hash<std::wstring>{}(folder.native())) * 0x100000001b3ULL;
        h = (h ^ static_cast<u64>(stamp.time_since_epoch().count())) * 0x100000001b3ULL;
    };
    std::error_code ec;
    mix(extract, fs::last_write_time(extract, ec));
    for (const fs::directory_entry& manifest : fs::directory_iterator(extract, ec)) {
        if (!manifest.is_directory(ec)) continue;
        // Asked of the folder itself: a directory_entry's time comes from its parent's listing, which NTFS does not
        // update when a file is added inside the folder.
        mix(manifest.path(), fs::last_write_time(manifest.path(), ec));
        for (const fs::directory_entry& bucket : fs::directory_iterator(manifest.path(), ec)) {
            if (bucket.is_directory(ec)) mix(bucket.path(), fs::last_write_time(bucket.path(), ec));
        }
    }
    return h;
}

}  // namespace

Result<StockIndex> StockIndex::load(const fs::path& install_root, const fs::path& corpus, const fs::path& registry_dir) {
    const std::string first_run = " Set the game folder and let the editor read the game's files (Settings > Game), then export again.";
    std::error_code ec;
    const bool corpus_found = !corpus.empty() && fs::is_directory(corpus, ec);
    if (install_root.empty()) {
        if (detail::g_mutant_no_fallback) {
            return std::vector{refusal(export_codes::kNoInstall, "Echo VR was not found on this PC, so the editor cannot tell which files the game already ships." + first_run)};
        }
        return load_extract_only(corpus, registry_dir, first_run);
    }
    if (!corpus_found) {
        return std::vector{refusal(export_codes::kNoCorpus, "The game's extracted files are missing, so the editor cannot compare this map with them." + first_run,
                                   echo::path_utf8(corpus))};
    }
    Result<GameData> data = read_game_data(install_root);
    if (!data.has_value()) {
        std::vector<Diagnostic> why{refusal(export_codes::kNoInstall, "The game's data could not be read." + first_run, echo::path_utf8(install_root))};
        why.insert(why.end(), data.diagnostics().begin(), data.diagnostics().end());
        return why;
    }

    StockIndex index;
    index.sha_cache_ = std::make_shared<ShaCache>();
    index.corpora_[0] = corpus;
    bool main_found = false;
    for (const DataManifest& m : data.value().manifests) {
        const std::optional<u64> id = parse_hex(m.name);
        const int slot = id == kfclvl::kStockManifestMain ? 0 : id == kfclvl::kStockManifestAux ? 1 : -1;
        if (slot < 0) continue;
        main_found = main_found || slot == 0;
        index.corpora_[slot] = slot == 0 ? corpus : corpus.parent_path() / m.name;
        for (const ResourceIndexEntry& row : m.manifest.resources) {
            index.rows_[{row.type_hash, row.resource_hash}][slot] = row.size;
        }
    }
    if (!main_found) {
        return std::vector{refusal(export_codes::kNoInstall, "The game's main data manifest is missing; repair the game in the Oculus app." + first_run,
                                   echo::path_utf8(install_root))};
    }

    index.use_stock_scripts(install_root);
    if (std::vector<Diagnostic> why = index.read_session_tables(corpus, registry_dir, first_run); !why.empty()) return why;
    return index;
}

std::optional<Diagnostic> StockIndex::extract_layout_problem(const fs::path& corpus) {
    std::error_code ec;
    if (corpus.empty() || !fs::is_directory(corpus, ec)) {
        return refusal(export_codes::kNoInstall, "Echo VR was not found on this PC and the editor has no copy of the game's files, so it "
                                                 "cannot tell which files the game already ships.");
    }
    const fs::path folder = corpus.has_filename() ? corpus : corpus.parent_path();
    if (!fs::equivalent(manifest_folder(folder.parent_path(), kfclvl::kStockManifestMain), folder, ec)) return layout_refusal(folder);
    return std::nullopt;
}

Result<StockIndex> StockIndex::load_extract_only(const fs::path& corpus, const fs::path& registry_dir, const std::string& first_run) {
    if (std::optional<Diagnostic> problem = extract_layout_problem(corpus)) {
        problem->message += first_run;
        return std::vector{std::move(*problem)};
    }
    const fs::path     folder  = corpus.has_filename() ? corpus : corpus.parent_path();
    Result<StockIndex> extract = cached_extract(folder.parent_path());
    if (!extract.has_value()) {
        Diagnostic layout = layout_refusal(folder);
        layout.message += first_run;
        std::vector<Diagnostic> why{std::move(layout)};   // the extract's own refusals follow as the detail
        why.insert(why.end(), extract.diagnostics().begin(), extract.diagnostics().end());
        return why;
    }
    StockIndex index    = std::move(extract.value());
    index.extract_only_ = true;
    if (std::vector<Diagnostic> why = index.read_session_tables(folder, registry_dir, first_run); !why.empty()) return why;
    return index;
}

std::vector<Diagnostic> StockIndex::read_session_tables(const fs::path& corpus, const fs::path& registry_dir, const std::string& first_run) {
    const std::string archive_bucket = corpus_bucket_name(static_cast<u64>(rad_hash(kArchiveType)));
    for (std::string_view level : kSessionLevels) {
        const fs::path          file = corpus / archive_bucket / corpus_file_name(static_cast<u64>(rad_hash(level)));
        Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file);
        const auto entries = bytes.has_value() ? load_list_entries(bytes.value()) : std::nullopt;
        if (!entries) {
            return std::vector{refusal(export_codes::kNoCorpus, "The load list of the session level " + std::string(level) +
                                                                    " is missing from the game's extracted files or cannot be read." + first_run,
                                       echo::path_utf8(file))};
        }
        if (!(extract_only_ && detail::g_mutant_fallback_skips_session)) session_held_.insert(entries->begin(), entries->end());
    }

    if (std::vector<Diagnostic> why = read_roster(registry_dir, roster_parents_); !why.empty()) return why;

    Result<std::vector<std::string>> roles = tsv_rows(registry_dir / kRolesFile, levels::kRolesColumns[0]);
    if (!roles.has_value()) return std::vector<Diagnostic>(roles.diagnostics().begin(), roles.diagnostics().end());
    for (const std::string& line : roles.value()) {
        const std::vector<std::string_view> cells = split_tabs(line);   // level_hash name role parent_hash loader_hash host_hash evidence
        const std::optional<u64>               hash = cells.size() >= 4 ? parse_hex(cells[0]) : std::nullopt;
        const std::optional<levels::StockRole> role = cells.size() >= 4 ? levels::parse_role(cells[2]) : std::nullopt;
        const std::optional<u64>               parent = cells.size() >= 4 ? parse_hex(cells[3]) : std::nullopt;
        if (!hash || !role || !parent || static_cast<u64>(rad_hash(cells[1])) != *hash || !roster_parents_.contains(*hash)) {
            return {refusal(export_codes::kNoRoster, "The editor's level role table has a damaged row; reinstall the editor.", line)};
        }
        roles_[*hash] = {std::string(cells[1]), *hash, *role, levels::replacement_scope(*role), *parent};
    }
    return {};
}

Result<StockIndex> StockIndex::load(const fs::path& path, platform::Platform platform) {
    // `path` is the extract or, as every other extract reader takes it, its main manifest folder.
    const fs::path   folder = path.filename().empty() ? path.parent_path() : path;
    const std::string folder_name = echo::path_utf8(folder.filename());
    const bool        is_main_manifest = folder_name.size() == 16 && parse_hex(folder_name) == kfclvl::kStockManifestMain;
    const fs::path    extract_root = is_main_manifest ? folder.parent_path() : path;
    Result<StockIndex> extract = read_extract(extract_root);
    if (!extract.has_value() || platform != platform::Platform::Win10) return extract;
    if (std::vector<Diagnostic> why = read_roster(registry_dir(), extract.value().roster_parents_); !why.empty()) return why;
    return extract;
}

Result<StockIndex> StockIndex::read_extract(const fs::path& extract_root) {
    std::error_code ec;
    if (extract_root.empty() || !fs::is_directory(extract_root, ec)) {
        return std::vector{refusal(export_codes::kNoCorpus, "The game's extracted files are missing.", echo::path_utf8(extract_root))};
    }
    StockIndex index;
    index.sha_cache_    = std::make_shared<ShaCache>();
    index.walked_sizes_ = true;
    bool main_found = false;
    for (const fs::directory_entry& manifest : fs::directory_iterator(extract_root, ec)) {
        const std::string        manifest_name = echo::path_utf8(manifest.path().filename());
        const std::optional<u64> id = manifest_name.size() == 16 ? parse_hex(manifest_name) : std::nullopt;
        const int slot = id == kfclvl::kStockManifestMain ? 0 : id == kfclvl::kStockManifestAux ? 1 : -1;
        if (slot < 0 || !manifest.is_directory(ec)) continue;
        main_found = main_found || slot == 0;
        index.corpora_[slot] = manifest.path();
        for (const fs::directory_entry& bucket : fs::directory_iterator(manifest.path(), ec)) {
            if (!bucket.is_directory(ec)) continue;
            const std::string        bucket_name = echo::path_utf8(bucket.path().filename());
            const std::optional<u64> type = stem_key(bucket_name);
            if (!type) continue;
            for (const fs::directory_entry& file : fs::directory_iterator(bucket.path(), ec)) {
                if (!file.is_regular_file(ec)) continue;
                const std::optional<u64> name = stem_key(echo::path_utf8(file.path().stem()));
                if (!name) continue;
                const Key key{*type, *name};
                std::optional<u32>& size = index.rows_[key][slot];
                if (size) {
                    return std::vector{refusal(export_codes::kNoCorpus, "Two extracted files hold the same game resource, so the extract is ambiguous.",
                                               echo::path_utf8(file.path()))};
                }
                size = static_cast<u32>(file.file_size(ec));
                index.files_[key][slot] = bucket_name + "/" + echo::path_utf8(file.path().filename());
            }
        }
    }
    if (ec || !main_found) {
        return std::vector{refusal(export_codes::kNoCorpus, "The extract has no readable main manifest folder.", echo::path_utf8(extract_root))};
    }
    return index;
}

Result<StockIndex> StockIndex::cached_extract(const fs::path& extract_root) {
    struct Walked {
        fs::path   root;
        u64        fingerprint{};
        StockIndex index;
    };
    static std::mutex            mutex;
    static std::optional<Walked> walked;
    const std::lock_guard        lock(mutex);
    const u64                    fingerprint = extract_fingerprint(extract_root);
    if (detail::g_mutant_no_index_cache || !walked || walked->root != extract_root || walked->fingerprint != fingerprint) {
        ++detail::g_extract_only_walks;
        Result<StockIndex> extract = read_extract(extract_root);
        if (!extract.has_value()) {
            walked.reset();
            return extract;
        }
        walked.emplace(Walked{extract_root, fingerprint, std::move(extract.value())});
    }
    StockIndex copy = walked->index;
    copy.sha_cache_ = std::make_shared<ShaCache>();   // each export keeps its own, as an uncached load did
    return copy;
}

Result<StockIndex> StockIndex::from_keys(platform::Platform platform, std::span<const StockKeySize> keys) {
    StockIndex index;
    index.sha_cache_ = std::make_shared<ShaCache>();
    index.rows_.reserve(keys.size());
    for (const StockKeySize& k : keys) {
        std::optional<u32>& size = index.rows_[{k.type, k.name}][0];
        if (!size) size = k.size;
    }
    if (platform == platform::Platform::Win10) {
        if (std::vector<Diagnostic> why = read_roster(registry_dir(), index.roster_parents_); !why.empty()) return why;
    }
    return index;
}

Result<StockIndex> StockIndex::from_files(std::shared_ptr<const StockFiles> files) {
    StockIndex index;
    index.sha_cache_ = std::make_shared<ShaCache>();
    for (const StockFiles::Entry& e : files->entries()) index.rows_[{e.type, e.name}][e.slot] = e.size;
    index.packaged_ = std::move(files);
    return index;
}

std::span<const Sha256> StockIndex::shas_of_type(u64 type) const {
    {
        const std::lock_guard hold(sha_cache_->lock);
        if (const auto hit = sha_cache_->by_type.find(type); hit != sha_cache_->by_type.end()) return hit->second;
    }
    // A file that cannot be read or hashed is left out: its rows then count as not native and are refused
    // downstream, never passed through.
    std::vector<Sha256> shas;
    for (const auto& [key, sizes] : rows_) {
        if (key.first != type) continue;
        for (std::size_t slot = 0; slot < sizes.size(); ++slot) {
            if (!sizes[slot]) continue;
            const Result<std::vector<u8>> bytes = read_file(slot, key);
            const std::optional<Sha256>   sha = bytes.has_value() ? dist::sha256_of(bytes.value()) : std::nullopt;
            if (sha) shas.push_back(*sha);
        }
    }
    std::sort(shas.begin(), shas.end());
    shas.erase(std::unique(shas.begin(), shas.end()), shas.end());
    const std::lock_guard hold(sha_cache_->lock);
    return sha_cache_->by_type.emplace(type, std::move(shas)).first->second;
}

fs::path StockIndex::file_path(std::size_t slot, const Key& key) const {
    if (const auto it = files_.find(key); it != files_.end()) return corpora_[slot] / echo::path_from_utf8(it->second[slot]);
    return corpora_[slot] / corpus_bucket_name(key.first) / corpus_file_name(key.second);
}

Result<std::vector<u8>> StockIndex::read_file(std::size_t slot, const Key& key) const {
    return packaged_ ? packaged_->read(key.first, key.second, slot) : fs_bytes::read_all_bytes(file_path(slot, key));
}

bool StockIndex::contains(u64 type, u64 name) const noexcept { return rows_.contains({type, name}); }

Result<std::vector<u8>> StockIndex::bytes_of(u64 type, u64 name) const {
    const auto row = rows_.find({type, name});
    for (std::size_t slot = 0; row != rows_.end() && slot < row->second.size(); ++slot) {
        if (!row->second[slot]) continue;
        Result<std::vector<u8>> read = read_file(slot, {type, name});
        if (!read.has_value() && !packaged_) {
            return std::vector{refusal(export_codes::kNoCorpus,
                                       "A file the game ships is missing from the editor's copy of the game's files. Let the editor read the "
                                       "game's files again (Settings > Game).",
                                       echo::path_utf8(file_path(slot, {type, name})))};
        }
        return read;
    }
    return std::vector{refusal(export_codes::kNoCorpus, "The game does not ship this file.", {})};
}

Result<Sha256> StockIndex::sha256_of(u64 type, u64 name) const {
    Result<std::vector<u8>> read = bytes_of(type, name);
    if (!read.has_value()) return std::vector<Diagnostic>(read.diagnostics().begin(), read.diagnostics().end());
    const std::string hex = digest_hex(Digest::Sha256, read.value());
    Sha256            sha{};
    for (std::size_t i = 0; i < sha.size() && 2 * i + 1 < hex.size(); ++i) {
        sha[i] = static_cast<u8>(std::stoul(hex.substr(2 * i, 2), nullptr, 16));
    }
    return sha;
}

Result<bool> StockIndex::same_bytes(u64 type, u64 name, std::span<const u8> bytes) const {
    const auto row = rows_.find({type, name});
    if (row == rows_.end()) return false;
    // A key both manifests hold counts as unchanged only when it equals both. Only a game manifest's size may answer
    // "different" unhashed: a walked size is a stat from the walk, and a file overwritten in place since keeps the
    // folder times the cached walk is keyed on, so it is judged by its digest, read now.
    if (!walked_sizes_ || detail::g_mutant_walked_size_differs) {
        for (std::size_t slot = 0; slot < row->second.size(); ++slot) {
            if (row->second[slot] && *row->second[slot] != bytes.size()) return false;
        }
    }
    const std::string candidate = digest_hex(Digest::Sha256, bytes);
    for (std::size_t slot = 0; slot < row->second.size(); ++slot) {
        if (!row->second[slot]) continue;
        std::string stock;
        {
            const std::lock_guard hold(sha_cache_->lock);
            if (const auto hit = sha_cache_->sha256[slot].find({type, name}); hit != sha_cache_->sha256[slot].end()) stock = hit->second;
        }
        if (stock.empty()) {
            Result<std::vector<u8>> read = read_file(slot, {type, name});
            if (!read.has_value() && packaged_) return std::vector<Diagnostic>(read.diagnostics().begin(), read.diagnostics().end());
            if (!read.has_value()) {
                return std::vector{refusal(export_codes::kNoCorpus,
                                           "A file the game ships is missing from the editor's copy of the game's files, so the map cannot be "
                                           "compared with it. Let the editor read the game's files again (Settings > Game).",
                                           echo::path_utf8(file_path(slot, {type, name})))};
            }
            stock = digest_hex(Digest::Sha256, read.value());
            const std::lock_guard hold(sha_cache_->lock);
            sha_cache_->sha256[slot].emplace(Key{type, name}, stock);
        }
        if (stock.empty() || candidate.empty()) {
            return std::vector{refusal("KFCLVL.DIGEST", "SHA-256 is unavailable from Windows CNG, so the map cannot be compared with the game's files")};
        }
        if (stock != candidate) return false;
    }
    return true;
}

bool StockIndex::session_held(u64 type, u64 name) const noexcept { return session_held_.contains({type, name}); }

std::optional<StockLevelInfo> StockIndex::level(std::string_view name) const {
    const auto it = roles_.find(static_cast<u64>(rad_hash(name)));
    if (it == roles_.end() || it->second.name != name) return std::nullopt;
    return it->second;
}

std::optional<u64> StockIndex::stock_parent(u64 level_hash) const noexcept {
    const auto it = roster_parents_.find(level_hash);
    return it == roster_parents_.end() ? std::nullopt : std::optional<u64>(it->second);
}

namespace {

constexpr std::array<u8, 8> kHashesMagicV1{'E', 'C', 'S', 'H', '1', 0, 0, 0};
constexpr std::array<u8, 8> kHashesMagic{'E', 'C', 'S', 'H', '2', 0, 0, 0};
constexpr std::size_t       kHashesHeadV1 = 8 + 32 + 3 * 8;
constexpr std::size_t       kHashesHead = 8 + 32 + 4 * 8;
constexpr std::size_t       kHashesTrailer = 32;
constexpr std::size_t       kBlockEntrySize = 8 + 8 + 4;
constexpr std::size_t       kBlockSize = nevrmap::kStockBlockSize;
constexpr std::size_t       kReadChunk = std::size_t{4} << 20;   // a multiple of kBlockSize, so chunk blocks are file-aligned
static_assert(kReadChunk % kBlockSize == 0);
constexpr std::string_view  kHashesDamaged = "STOCK.HASHES_DAMAGED";
constexpr std::string_view  kHashesUnreadable = "STOCK.HASHES_UNREADABLE";
constexpr std::string_view  kHashesStopped = "STOCK.HASHES_STOPPED";

std::string lower_ascii(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return text;
}

template <class T>
void append_raw(std::vector<u8>& out, const T& value) {
    const auto* bytes = reinterpret_cast<const u8*>(&value);
    out.insert(out.end(), bytes, bytes + sizeof(T));
}

void append_text(std::vector<u8>& out, std::string_view text) {
    out.insert(out.end(), text.begin(), text.end());
    out.push_back(0);
}

u64 write_ticks(const fs::directory_entry& entry, std::error_code& ec) {
    return static_cast<u64>(entry.last_write_time(ec).time_since_epoch().count());
}

// One SHA-256 object for many messages. A worker opens one and reuses it, since opening CNG for every 4 KiB
// block would cost more than hashing the block.
class Sha256Hasher {
public:
    Sha256Hasher() {
        ok_ = BCryptOpenAlgorithmProvider(&alg_, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_HASH_REUSABLE_FLAG) == 0 &&
              BCryptCreateHash(alg_, &hash_, nullptr, 0, nullptr, 0, BCRYPT_HASH_REUSABLE_FLAG) == 0;
    }
    ~Sha256Hasher() {
        if (hash_ != nullptr) BCryptDestroyHash(hash_);
        if (alg_ != nullptr) BCryptCloseAlgorithmProvider(alg_, 0);
    }
    Sha256Hasher(const Sha256Hasher&) = delete;
    Sha256Hasher& operator=(const Sha256Hasher&) = delete;

    void add(std::span<const u8> bytes) {
        // BCryptHashData takes a ULONG length.
        for (std::size_t at = 0; ok_ && at < bytes.size();) {
            const std::size_t n = std::min<std::size_t>(bytes.size() - at, std::size_t{1} << 30);
            ok_ = BCryptHashData(hash_, const_cast<PUCHAR>(bytes.data() + at), static_cast<ULONG>(n), 0) == 0;
            at += n;
        }
    }
    // The digest of everything added since the last finish, which starts the next message. Once a call fails the
    // hasher stays failed and this is nullopt.
    std::optional<Sha256> finish() {
        Sha256 out{};
        ok_ = ok_ && BCryptFinishHash(hash_, out.data(), static_cast<ULONG>(out.size()), 0) == 0;
        if (!ok_) return std::nullopt;
        return out;
    }

private:
    BCRYPT_ALG_HANDLE  alg_ = nullptr;
    BCRYPT_HASH_HANDLE hash_ = nullptr;
    bool               ok_ = false;
};

u64 sha_prefix(const Sha256& sha) {
    u64 prefix = 0;
    std::memcpy(&prefix, sha.data(), sizeof prefix);
    return prefix;
}

// Shifted by 8 it equals itself, so it also has period 1, 2 or 4 if it has any of those.
bool repeats_every_8_bytes(const u8* block) { return std::memcmp(block, block + 8, kBlockSize - 8) == 0; }

constexpr u64 kFingerprintTop = [] {   // P^(kBlockSize - 1): the weight of the byte leaving the window
    u64 power = 1;
    for (std::size_t i = 1; i < kBlockSize; ++i) power *= nevrmap::kStockFingerprintPrime;
    return power;
}();

bool block_less(const StockBlock& a, const StockBlock& b) {
    return a.fingerprint != b.fingerprint ? a.fingerprint < b.fingerprint : a.sha_prefix < b.sha_prefix;
}

// Every whole aligned block of `bytes` that doesn't repeat itself; false when SHA-256 is unavailable.
bool append_blocks(std::span<const u8> bytes, u32 resource, Sha256Hasher& hasher, std::vector<StockBlock>& out) {
    for (std::size_t at = 0; at + kBlockSize <= bytes.size(); at += kBlockSize) {
        const u8* block = bytes.data() + at;
        if (repeats_every_8_bytes(block)) continue;
        hasher.add({block, kBlockSize});
        const std::optional<Sha256> sha = hasher.finish();
        if (!sha) return false;
        out.push_back({stock_block_fingerprint(block), sha_prefix(*sha), resource});
    }
    return true;
}

// "ECSH2\0\0\0", fingerprint, the four section counts (u64), the sections, then the sha256 of all of it.
// Each block is its fingerprint, its sha prefix and its resource index (u64, u64, u32).
std::optional<std::vector<u8>> encode_stock_hashes(const StockHashes& hashes) {
    std::vector<u8> out;
    out.reserve(kHashesHead + hashes.resource_sha256.size() * 32 + hashes.keys.size() * 16 + hashes.scripts.size() * 40 +
                hashes.blocks.size() * kBlockEntrySize + kHashesTrailer);
    out.insert(out.end(), kHashesMagic.begin(), kHashesMagic.end());
    append_raw(out, hashes.fingerprint);
    append_raw(out, u64{hashes.resource_sha256.size()});
    append_raw(out, u64{hashes.keys.size()});
    append_raw(out, u64{hashes.scripts.size()});
    append_raw(out, u64{hashes.blocks.size()});
    for (const Sha256& sha : hashes.resource_sha256) append_raw(out, sha);
    for (const auto& [type, name] : hashes.keys) {
        append_raw(out, type);
        append_raw(out, name);
    }
    for (const StockScript& script : hashes.scripts) {
        append_raw(out, script.hash);
        append_raw(out, script.file_sha256);
    }
    for (const StockBlock& block : hashes.blocks) {
        append_raw(out, block.fingerprint);
        append_raw(out, block.sha_prefix);
        append_raw(out, block.resource);
    }
    const std::optional<Sha256> trailer = sha256_of(out);
    if (!trailer) return std::nullopt;
    append_raw(out, *trailer);
    return out;
}

template <class T, class Less>
bool strictly_ascending(const std::vector<T>& items, Less less) {
    return std::adjacent_find(items.begin(), items.end(), [&](const T& a, const T& b) { return !less(a, b); }) == items.end();
}

Result<StockHashes> parse_stock_hashes(std::span<const u8> bytes, const fs::path& file) {
    const auto damaged = [&](std::string_view why) -> Result<StockHashes> {
        return std::vector{refusal(kHashesDamaged, "The stock hash list " + echo::path_utf8(file.filename()) + " " + std::string(why) + "; write it again.",
                                   echo::path_utf8(file))};
    };
    const bool v1 = bytes.size() >= kHashesMagicV1.size() && std::equal(kHashesMagicV1.begin(), kHashesMagicV1.end(), bytes.begin());
    const bool v2 = bytes.size() >= kHashesMagic.size() && std::equal(kHashesMagic.begin(), kHashesMagic.end(), bytes.begin());
    const std::size_t head = v1 ? kHashesHeadV1 : kHashesHead;
    if ((!v1 && !v2) || bytes.size() < head + kHashesTrailer) return damaged("is not an ECSH1 or ECSH2 file");
    const std::span<const u8>   body = bytes.first(bytes.size() - kHashesTrailer);
    const std::optional<Sha256> sum = sha256_of(body);
    if (!sum || !std::equal(sum->begin(), sum->end(), bytes.end() - kHashesTrailer)) return damaged("is cut short or changed");

    std::size_t at = kHashesMagic.size();
    const auto  take = [&](void* out, std::size_t size) {
        if (size != 0) std::memcpy(out, bytes.data() + at, size);
        at += size;
    };
    StockHashes hashes;
    take(hashes.fingerprint.data(), 32);
    std::array<u64, 4> counts{};
    take(counts.data(), v1 ? 3 * sizeof(u64) : sizeof(counts));
    const u64 room = body.size() - head;
    // Each bound is checked before the products are summed, so the sum cannot wrap.
    if (counts[0] > room / 32 || counts[1] > room / 16 || counts[2] > room / 40 || counts[3] > room / kBlockEntrySize ||
        counts[0] * 32 + counts[1] * 16 + counts[2] * 40 + counts[3] * kBlockEntrySize != room) {
        return damaged("has sections that do not add up to its size");
    }
    hashes.resource_sha256.resize(counts[0]);
    take(hashes.resource_sha256.data(), counts[0] * 32);
    hashes.keys.resize(counts[1]);
    for (auto& [type, name] : hashes.keys) {
        take(&type, 8);
        take(&name, 8);
    }
    hashes.scripts.resize(counts[2]);
    for (StockScript& script : hashes.scripts) {
        take(&script.hash, 8);
        take(script.file_sha256.data(), 32);
    }
    hashes.blocks.resize(counts[3]);
    for (StockBlock& block : hashes.blocks) {
        take(&block.fingerprint, 8);
        take(&block.sha_prefix, 8);
        take(&block.resource, 4);
    }
    if (!strictly_ascending(hashes.resource_sha256, std::less<>{}) || !strictly_ascending(hashes.keys, std::less<>{}) ||
        !strictly_ascending(hashes.scripts, [](const StockScript& a, const StockScript& b) { return a.hash < b.hash; }) ||
        !strictly_ascending(hashes.blocks, block_less)) {
        return damaged("is not sorted");
    }
    const u64 files = counts[1] + counts[2];
    if (std::ranges::any_of(hashes.blocks, [&](const StockBlock& b) { return b.resource >= files && b.resource != kUnlistedResource; })) {
        return damaged("has a block of a file it does not list");
    }
    return hashes;
}

Status write_hashes_file(const StockHashes& hashes, const fs::path& out) {
    const std::optional<std::vector<u8>> bytes = encode_stock_hashes(hashes);
    if (!bytes) return Status({refusal("KFCLVL.DIGEST", "SHA-256 is unavailable from Windows CNG, so the stock hash list cannot be written")});
    std::error_code ec;
    if (out.has_parent_path()) fs::create_directories(out.parent_path(), ec);
    fs::path partial = out;
    partial += ".partial";
    Status wrote = fs_bytes::write_all_bytes(partial, *bytes);
    if (!wrote.ok()) return wrote;
    fs::rename(partial, out, ec);
    if (ec) {
        fs::remove(partial, ec);
        return Status({refusal("RENAME", "could not move the finished stock hash list into place", echo::path_utf8(out))});
    }
    return {};
}

}  // namespace

bool StockHashes::contains_bytes_sha256(const Sha256& sha256) const {
    return std::binary_search(resource_sha256.begin(), resource_sha256.end(), sha256) ||
           std::ranges::any_of(scripts, [&](const StockScript& script) { return script.file_sha256 == sha256; });
}

bool StockHashes::contains(u64 type, u64 name) const { return std::binary_search(keys.begin(), keys.end(), std::pair{type, name}); }

bool StockHashes::is_stock_script(u64 hash) const { return std::ranges::binary_search(scripts, hash, {}, &StockScript::hash); }

u64 stock_block_fingerprint(const u8* block) noexcept {
    u64 h = 0;
    for (std::size_t k = 0; k < kBlockSize; ++k) h = h * nevrmap::kStockFingerprintPrime + block[k];
    return h;
}

struct StockHashes::BlockFilter::State {
    std::once_flag   built;
    std::vector<u64> words;
    unsigned         shift = 64;   // a slot is the top (64 - shift) bits of the mixed fingerprint
};

StockHashes::BlockFilter::BlockFilter() : state(std::make_shared<State>()) {}
StockHashes::BlockFilter::BlockFilter(const BlockFilter&) : BlockFilter() {}
StockHashes::BlockFilter& StockHashes::BlockFilter::operator=(const BlockFilter&) {
    state = std::make_shared<State>();
    return *this;
}

namespace {

// The bitmap slot of a fingerprint. Mixed first: the fingerprint's low bits depend on few input bits (the lowest
// is the parity of the byte sum), so they would crowd slots for structured data.
u64 filter_slot(u64 fingerprint, unsigned shift) { return (fingerprint * 0x9E3779B97F4A7C15ULL) >> shift; }

void build_filter(StockHashes::BlockFilter::State& filter, std::span<const StockBlock> blocks) {
    // About 32 slots per block (a hit rate near 3% on bytes that are not stock), capped at 2^27 bits (16 MiB).
    unsigned log2 = 12;
    while (log2 < 27 && (u64{1} << log2) < u64{blocks.size()} * 32) ++log2;
    filter.shift = 64 - log2;
    filter.words.assign((std::size_t{1} << log2) / 64, 0);
    for (const StockBlock& block : blocks) {
        const u64 slot = filter_slot(block.fingerprint, filter.shift);
        filter.words[slot >> 6] |= u64{1} << (slot & 63);
    }
}

}  // namespace

std::optional<BlockHit> StockHashes::find_stock_block(std::span<const u8> bytes) const {
    if (blocks.empty() || bytes.size() < kBlockSize) return std::nullopt;
    BlockFilter::State& filter = *block_filter.state;
    std::call_once(filter.built, [&] { build_filter(filter, blocks); });

    std::optional<Sha256Hasher> hasher;
    const auto confirm = [&](u64 fingerprint, std::size_t at) -> std::optional<BlockHit> {
        auto it = std::lower_bound(blocks.begin(), blocks.end(), fingerprint, [](const StockBlock& b, u64 f) { return b.fingerprint < f; });
        if (it == blocks.end() || it->fingerprint != fingerprint) return std::nullopt;
        if (!hasher) hasher.emplace();
        hasher->add(bytes.subspan(at, kBlockSize));
        const std::optional<Sha256> sha = hasher->finish();
        // A check that cannot run never passes game files through.
        if (!sha) return BlockHit{at, it->resource};
        for (const u64 prefix = sha_prefix(*sha); it != blocks.end() && it->fingerprint == fingerprint; ++it) {
            if (it->sha_prefix == prefix) return BlockHit{at, it->resource};
        }
        return std::nullopt;
    };

    const u64* words = filter.words.data();
    u64        h = stock_block_fingerprint(bytes.data());
    for (std::size_t at = 0;; ++at) {
        const u64 slot = filter_slot(h, filter.shift);
        if ((words[slot >> 6] >> (slot & 63)) & 1) {
            if (const std::optional<BlockHit> hit = confirm(h, at)) return hit;
        }
        if (at + kBlockSize == bytes.size()) return std::nullopt;
        h = (h - u64{bytes[at]} * kFingerprintTop) * nevrmap::kStockFingerprintPrime + bytes[at + kBlockSize];
    }
}

u64 StockHashes::resource_name(u32 resource) const {
    if (resource < keys.size()) return keys[resource].second;
    if (resource - keys.size() < scripts.size()) return scripts[resource - keys.size()].hash;
    return 0;
}

Result<std::vector<u8>> StockIndex::script_bytes(u64 hash) const {
    const auto script = scripts_.find(hash);
    if (script == scripts_.end() && extract_only_) {
        return std::vector{refusal(export_codes::kNoInstall,
                                   "This map re-uses one of the game's scripts, which the editor reads from the Echo VR folder. Set the game "
                                   "folder in Settings, then export again.", {})};
    }
    if (script == scripts_.end()) return std::vector{refusal(export_codes::kNoInstall, "The game does not ship this script.", {})};
    const fs::path          file = scripts_dir_ / echo::path_from_utf8(script->second);
    Result<std::vector<u8>> read = fs_bytes::read_all_bytes(file);
    if (!read.has_value()) return std::vector{refusal(export_codes::kNoInstall, "A script the game ships cannot be read.", echo::path_utf8(file))};
    return read;
}

std::vector<u64> StockIndex::stock_script_hashes() const {
    std::vector<u64> hashes;
    hashes.reserve(scripts_.size());
    for (const auto& [hash, name] : scripts_) hashes.push_back(hash);
    std::sort(hashes.begin(), hashes.end());
    return hashes;
}

void StockIndex::use_stock_scripts(const fs::path& install_root) {
    scripts_.clear();
    scripts_dir_ = install_root / "bin" / "win10" / "scripts";
    std::error_code ec;
    for (const fs::directory_entry& file : fs::directory_iterator(scripts_dir_, ec)) {
        const std::string name = echo::path_utf8(file.path().filename());
        if (name.size() != 20 || lower_ascii(name.substr(16)) != ".dll" || !file.is_regular_file(ec)) continue;
        if (const std::optional<u64> hash = parse_hex(std::string_view(name).substr(0, 16))) scripts_.emplace(*hash, name);
    }
}

std::string StockIndex::relative_file(std::size_t slot, const Key& key) const {
    if (const auto it = files_.find(key); it != files_.end()) return it->second[slot];
    return corpus_bucket_name(key.first) + "/" + corpus_file_name(key.second);
}

void StockIndex::follow_hashing(std::shared_ptr<HashProgress> progress) { sha_cache_->progress = std::move(progress); }

const Result<StockHashes>& StockIndex::stock_hashes() const {
    std::call_once(sha_cache_->hashes_once, [this] {
        sha_cache_->hashes = std::make_unique<const Result<StockHashes>>(packaged_ ? hash_packaged_files() : hash_stock_files());
    });
    return *sha_cache_->hashes;
}

bool StockIndex::contains_bytes_sha256(const Sha256& sha256) const {
    const Result<StockHashes>& hashes = stock_hashes();
    return !hashes.has_value() || hashes.value().contains_bytes_sha256(sha256);
}

std::optional<StockHashes> StockIndex::cached_hashes(const Sha256& fingerprint) const {
    if (hash_cache_.empty()) return std::nullopt;
    Result<StockHashes> cached = read_stock_hashes(hash_cache_);
    if (!cached.has_value() || cached.value().fingerprint != fingerprint) return std::nullopt;
    return std::move(cached.value());
}

// Sorts what the workers found, takes `blocks` in, and keeps the list for the next run.
StockHashes StockIndex::finish_hashes(StockHashes hashes, std::vector<std::vector<StockBlock>> blocks) const {
    std::sort(hashes.resource_sha256.begin(), hashes.resource_sha256.end());
    hashes.resource_sha256.erase(std::unique(hashes.resource_sha256.begin(), hashes.resource_sha256.end()), hashes.resource_sha256.end());
    std::size_t block_count = 0;
    for (const std::vector<StockBlock>& found : blocks) block_count += found.size();
    hashes.blocks.reserve(block_count);
    for (std::vector<StockBlock>& found : blocks) {
        hashes.blocks.insert(hashes.blocks.end(), found.begin(), found.end());
        std::vector<StockBlock>().swap(found);
    }
    // A block several files share keeps the lowest resource index, so the list is the same on every run.
    std::sort(hashes.blocks.begin(), hashes.blocks.end(),
              [](const StockBlock& a, const StockBlock& b) { return block_less(a, b) || (!block_less(b, a) && a.resource < b.resource); });
    hashes.blocks.erase(std::unique(hashes.blocks.begin(), hashes.blocks.end(),
                                    [](const StockBlock& a, const StockBlock& b) { return !block_less(a, b) && !block_less(b, a); }),
                        hashes.blocks.end());
    // A cache that cannot be written only costs the next run a rehash.
    if (!hash_cache_.empty()) (void)write_hashes_file(hashes, hash_cache_);
    return hashes;
}

Result<StockHashes> StockIndex::hash_packaged_files() const {
    const auto           no_digest = [] { return std::vector{refusal("KFCLVL.DIGEST", "SHA-256 is unavailable from Windows CNG, so the game's files cannot be hashed")}; };
    const Result<Sha256> fingerprint = packaged_->fingerprint();
    if (!fingerprint.has_value()) return std::vector<Diagnostic>(fingerprint.diagnostics().begin(), fingerprint.diagnostics().end());
    if (std::optional<StockHashes> cached = cached_hashes(fingerprint.value())) return std::move(*cached);

    StockHashes hashes;
    hashes.fingerprint = fingerprint.value();
    hashes.keys.reserve(rows_.size());
    for (const auto& [key, sizes] : rows_) hashes.keys.push_back(key);
    std::sort(hashes.keys.begin(), hashes.keys.end());

    struct Worker {
        Sha256Hasher            file_sha, block_sha;
        std::vector<StockBlock> blocks;
        std::vector<Sha256>     digests;
    };
    std::mutex                                           lock;
    std::unordered_map<std::thread::id, std::unique_ptr<Worker>> workers;
    std::atomic<bool>                                    failed{false};
    const Status read = packaged_->for_each([&](u64 type, u64 name, std::span<const u8> bytes) {
        if (bytes.size() < nevrmap::kStockBytesMinSize) return;
        Worker* worker = nullptr;
        {
            const std::lock_guard    hold(lock);
            std::unique_ptr<Worker>& mine = workers[std::this_thread::get_id()];
            if (!mine) mine = std::make_unique<Worker>();
            worker = mine.get();
        }
        const auto key = std::lower_bound(hashes.keys.begin(), hashes.keys.end(), Key{type, name});
        const u32  resource = key != hashes.keys.end() && *key == Key{type, name} ? static_cast<u32>(key - hashes.keys.begin()) : kUnlistedResource;
        worker->file_sha.add(bytes);
        const std::optional<Sha256> sha = worker->file_sha.finish();
        if (!sha || !append_blocks(bytes, resource, worker->block_sha, worker->blocks)) failed = true;
        else worker->digests.push_back(*sha);
    });
    if (!read.ok()) return std::vector<Diagnostic>(read.diagnostics().begin(), read.diagnostics().end());
    if (failed) return no_digest();
    std::vector<std::vector<StockBlock>> blocks;
    for (auto& [id, worker] : workers) {
        hashes.resource_sha256.insert(hashes.resource_sha256.end(), worker->digests.begin(), worker->digests.end());
        blocks.push_back(std::move(worker->blocks));
    }
    return finish_hashes(std::move(hashes), std::move(blocks));
}

Result<StockHashes> StockIndex::hash_stock_files() const {
    // Without the game's scripts list a stock script would read as the map's own and be uploaded.
    if (extract_only_ && scripts_dir_.empty()) {
        return std::vector{refusal(export_codes::kNoInstall,
                                   "Publishing needs the Echo VR folder: the editor reads the game's scripts there, so that a publish never "
                                   "uploads one of them. Set the game folder in Settings, then publish again.", {})};
    }
    struct Listed {
        std::string id;   // "<slot>/<bucket>/<file>", lower case
        fs::path    path;
        u64         size{};
        u64         written{};
    };
    std::vector<Listed> corpus_files;
    std::error_code     ec;
    for (std::size_t slot = 0; slot < corpora_.size(); ++slot) {
        if (corpora_[slot].empty() || !fs::is_directory(corpora_[slot], ec)) continue;
        for (const fs::directory_entry& bucket : fs::directory_iterator(corpora_[slot], ec)) {
            if (!bucket.is_directory(ec)) continue;
            const std::string prefix = std::to_string(slot) + "/" + lower_ascii(echo::path_utf8(bucket.path().filename())) + "/";
            for (const fs::directory_entry& file : fs::directory_iterator(bucket.path(), ec)) {
                if (!file.is_regular_file(ec)) continue;
                corpus_files.push_back({prefix + lower_ascii(echo::path_utf8(file.path().filename())), file.path(), file.file_size(ec), write_ticks(file, ec)});
            }
        }
    }
    std::sort(corpus_files.begin(), corpus_files.end(), [](const Listed& a, const Listed& b) { return a.id < b.id; });

    std::vector<Key> keys;
    keys.reserve(rows_.size());
    for (const auto& [key, sizes] : rows_) keys.push_back(key);
    std::sort(keys.begin(), keys.end());

    // Every manifest row must have its file, or a stock file could go unrecognised.
    std::unordered_set<std::string_view> present;
    present.reserve(corpus_files.size());
    for (const Listed& file : corpus_files) present.insert(file.id);
    std::size_t missing = 0;
    std::string first_missing;
    for (const Key& key : keys) {
        const StockSizes& sizes = rows_.at(key);
        for (std::size_t slot = 0; slot < sizes.size(); ++slot) {
            if (sizes[slot] && !present.contains(std::to_string(slot) + "/" + lower_ascii(relative_file(slot, key))) && missing++ == 0) {
                first_missing = echo::path_utf8(file_path(slot, key));
            }
        }
    }
    if (missing != 0) {
        return std::vector{refusal(export_codes::kNoCorpus,
                                   std::to_string(missing) + " files the game ships are missing from the editor's copy of the game's files, so "
                                   "they could not be told apart from a map's own files. Let the editor read the game's files again (Settings > Game).",
                                   first_missing)};
    }

    struct ListedScript {
        u64    hash{};
        Listed file;
    };
    std::vector<ListedScript> scripts;
    scripts.reserve(scripts_.size());
    for (const auto& [hash, name] : scripts_) {
        const fs::directory_entry entry(scripts_dir_ / echo::path_from_utf8(name), ec);
        scripts.push_back({hash, {lower_ascii(name), entry.path(), entry.file_size(ec), write_ticks(entry, ec)}});
    }
    std::sort(scripts.begin(), scripts.end(), [](const ListedScript& a, const ListedScript& b) { return a.hash < b.hash; });

    std::vector<u8> print;
    // ECSH2: a cached ECSH1 list (no blocks) never matches.
    append_text(print, "ECSH2 fingerprint");
    for (const Listed& file : corpus_files) {
        append_text(print, file.id);
        append_raw(print, file.size);
        append_raw(print, file.written);
    }
    for (const Key& key : keys) {
        append_raw(print, key);
        for (const std::optional<u32>& size : rows_.at(key)) append_raw(print, size ? u64{*size} : ~u64{0});
    }
    for (const ListedScript& script : scripts) {
        append_text(print, script.file.id);
        append_raw(print, script.file.size);
        append_raw(print, script.file.written);
    }
    const std::optional<Sha256> fingerprint = dist::sha256_of(print);
    if (!fingerprint) return std::vector{refusal("KFCLVL.DIGEST", "SHA-256 is unavailable from Windows CNG, so the game's files cannot be hashed")};

    if (std::optional<StockHashes> cached = cached_hashes(*fingerprint)) return std::move(*cached);

    // Each file's StockBlock::resource: its key's index, or keys.size() + its index among the listed scripts.
    std::unordered_map<std::string, u32> key_of_file;
    for (std::size_t i = 0; i < keys.size(); ++i) {
        const StockSizes& sizes = rows_.at(keys[i]);
        for (std::size_t slot = 0; slot < sizes.size(); ++slot) {
            if (sizes[slot]) key_of_file.emplace(std::to_string(slot) + "/" + lower_ascii(relative_file(slot, keys[i])), static_cast<u32>(i));
        }
    }
    const auto too_small = [](const Listed& file) { return file.size < nevrmap::kStockBytesMinSize; };
    const std::size_t        job_count = corpus_files.size() + scripts.size();
    std::vector<u32>         resources(job_count, kUnlistedResource);
    for (std::size_t i = 0; i < corpus_files.size(); ++i) {
        if (const auto key = key_of_file.find(corpus_files[i].id); key != key_of_file.end()) resources[i] = key->second;
    }
    for (std::size_t i = 0, listed = 0; i < scripts.size(); ++i) {
        if (!too_small(scripts[i].file)) resources[corpus_files.size() + i] = static_cast<u32>(keys.size() + listed++);
    }

    std::vector<Sha256>                  digests(job_count);
    std::vector<std::vector<StockBlock>> job_blocks(job_count);
    std::vector<u8>                      failed(job_count);
    std::atomic<std::size_t>             next{0};
    HashProgress&                        progress = *sha_cache_->progress;
    std::atomic<bool>                    stopped{false};
    const auto                           stop = [&] {
        if (!stopped && progress.stopped && progress.stopped()) stopped = true;
        return stopped.load();
    };
    u64 total = 0;
    for (const Listed& file : corpus_files) total += too_small(file) ? 0 : file.size;
    for (const ListedScript& script : scripts) total += too_small(script.file) ? 0 : script.file.size;
    progress.total = total;
    {
        const unsigned workers = std::clamp(std::thread::hardware_concurrency() / 4, 1u, 4u);
        std::vector<std::jthread> pool;
        for (unsigned w = 0; w < workers; ++w) {
            pool.emplace_back([&] {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                Sha256Hasher file_sha;
                Sha256Hasher block_sha;
                for (std::size_t job = next++; job < job_count && !stop(); job = next++) {
                    const Listed& file = job < corpus_files.size() ? corpus_files[job] : scripts[job - corpus_files.size()].file;
                    if (too_small(file)) continue;
                    try {
                        std::vector<StockBlock>& found = job_blocks[job];
                        found.reserve(static_cast<std::size_t>(file.size / kBlockSize));
                        bool blocks_hashed = true;
                        // A small file gets a small buffer; a file that grew since it was listed still reads in
                        // whole multiples of kBlockSize.
                        const std::size_t chunk = static_cast<std::size_t>(std::min<u64>(kReadChunk, (file.size + kBlockSize - 1) / kBlockSize * kBlockSize));
                        const Status      read = fs_bytes::read_in_chunks(file.path, chunk, [&](std::span<const u8> bytes) {
                            file_sha.add(bytes);
                            progress.read += bytes.size();
                            blocks_hashed = append_blocks(bytes, resources[job], block_sha, found);
                            return blocks_hashed && !stop();
                        });
                        const std::optional<Sha256> sha = file_sha.finish();
                        if (sha) digests[job] = *sha;
                        failed[job] = !read.ok() || !blocks_hashed || !sha;
                    } catch (const std::bad_alloc&) {
                        failed[job] = 1;
                    }
                }
            });
        }
    }
    if (stopped) return std::vector{refusal(kHashesStopped, "Reading the game's files was stopped.")};
    if (const auto bad = std::find(failed.begin(), failed.end(), u8{1}); bad != failed.end()) {
        const std::size_t job = static_cast<std::size_t>(bad - failed.begin());
        const fs::path&   file = job < corpus_files.size() ? corpus_files[job].path : scripts[job - corpus_files.size()].file.path;
        return std::vector{refusal(export_codes::kNoCorpus,
                                   std::to_string(std::count(failed.begin(), failed.end(), u8{1})) +
                                       " of the game's files could not be read or hashed, so they could not be told apart from a map's own files.",
                                   echo::path_utf8(file))};
    }

    StockHashes hashes;
    hashes.fingerprint = *fingerprint;
    for (std::size_t i = 0; i < corpus_files.size(); ++i) {
        if (!too_small(corpus_files[i])) hashes.resource_sha256.push_back(digests[i]);
    }
    hashes.keys = std::move(keys);
    for (std::size_t i = 0; i < scripts.size(); ++i) {
        if (!too_small(scripts[i].file)) hashes.scripts.push_back({scripts[i].hash, digests[corpus_files.size() + i]});
    }
    return finish_hashes(std::move(hashes), std::move(job_blocks));
}

Status write_stock_hashes(const StockIndex& stock, const fs::path& out) {
    const Result<StockHashes>& hashes = stock.stock_hashes();
    if (!hashes.has_value()) return Status(std::vector<Diagnostic>(hashes.diagnostics().begin(), hashes.diagnostics().end()));
    return write_hashes_file(hashes.value(), out);
}

Status write_stock_hashes(const StockHashes& hashes, const fs::path& out) { return write_hashes_file(hashes, out); }

Result<StockHashes> read_stock_hashes(const fs::path& file) {
    const Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file);
    if (!bytes.has_value()) {
        return std::vector{refusal(kHashesUnreadable, "The stock hash list " + echo::path_utf8(file.filename()) + " cannot be read.", echo::path_utf8(file))};
    }
    return parse_stock_hashes(bytes.value(), file);
}

}  // namespace echo::dist

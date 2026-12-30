#include <echo/foundation/data_overlay.hpp>

#include <echo/foundation/hex_key.hpp>
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <mutex>
#include <utility>

namespace echo {
namespace {

namespace fs = std::filesystem;

std::mutex                                      g_lock;
std::optional<DataOverlay>                      g_overlay;
std::map<std::string, std::size_t, std::less<>> g_reads;

bool hex_stem_value(std::string_view stem, u64& value) {
    if (stem.size() != 18 || stem[0] != '0' || (stem[1] != 'x' && stem[1] != 'X')) return false;
    const auto [end, ec] = std::from_chars(stem.data() + 2, stem.data() + stem.size(), value, 16);
    return ec == std::errc{} && end == stem.data() + stem.size();
}

// The file of `dir` that Setup kept under its name instead of its number; empty when there is none. Few files are, so
// a folder's named files are listed once and again only when the folder changes.
fs::path file_kept_by_name(const fs::path& dir, u64 hash) {
    struct Listing {
        fs::file_time_type                folder_time;
        std::unordered_map<u64, fs::path> files;
    };
    static std::mutex                  lock;
    static std::map<fs::path, Listing> listings;
    std::error_code                    ec;
    const fs::file_time_type           folder_time = fs::last_write_time(dir, ec);
    if (ec) return {};
    const std::lock_guard held(lock);
    const auto [at, fresh] = listings.try_emplace(dir);
    if (fresh || at->second.folder_time != folder_time) {
        at->second = {folder_time, {}};
        for (const fs::directory_entry& entry : fs::directory_iterator(dir, ec)) {
            const std::string stem = path_utf8(entry.path().stem());
            u64               number = 0;
            if (entry.path().extension() == ".bin" && !hex_stem_value(stem, number)) at->second.files.emplace(static_cast<u64>(rad_hash(stem)), entry.path());
        }
    }
    const auto file = at->second.files.find(hash);
    return file == at->second.files.end() ? fs::path() : file->second;
}

fs::path named_or_hex(const fs::path& root, std::string_view type_folder, std::string_view name, u64 hash) {
    const fs::path dir = root / std::string(type_folder);
    std::error_code ec;
    if (!name.empty()) {
        fs::path named = dir / (std::string(name) + ".bin");
        if (fs::exists(named, ec)) return named;
    }
    fs::path numbered = dir / foundation::HexKey(hash, foundation::kStemBin);
    if (fs::exists(numbered, ec)) return numbered;
    fs::path named = file_kept_by_name(dir, hash);
    return named.empty() ? numbered : named;
}

// The overlay that applies to `corpus`, copied out under the lock so no file I/O runs while it is held.
std::optional<DataOverlay> overlay_for(const fs::path& corpus) {
    const std::lock_guard held(g_lock);
    if (!g_overlay || g_overlay->corpus_root != corpus) return std::nullopt;
    return g_overlay;
}

void count_read(const DataOverlay& overlay, std::string_view type_folder, std::size_t n) {
    const std::lock_guard held(g_lock);
    if (!g_overlay || g_overlay->files_root != overlay.files_root) return;
    auto at = g_reads.find(type_folder);
    if (at == g_reads.end()) at = g_reads.emplace(std::string(type_folder), 0).first;
    at->second += n;
}

}  // namespace

void set_data_overlay(std::optional<DataOverlay> overlay) {
    const std::lock_guard held(g_lock);
    g_overlay = std::move(overlay);
    g_reads.clear();
}

std::optional<DataOverlay> data_overlay() {
    const std::lock_guard held(g_lock);
    return g_overlay;
}

fs::path data_file(const fs::path& corpus, std::string_view type_folder, std::string_view name, u64 hash) {
    const std::optional<DataOverlay> overlay = overlay_for(corpus);
    if (!overlay) return named_or_hex(corpus, type_folder, name, hash);
    fs::path staged = named_or_hex(overlay->files_root, type_folder, name, hash);
    std::error_code ec;
    if (fs::exists(staged, ec)) {
        count_read(*overlay, type_folder, 1);
        return staged;
    }
    if (hash == overlay->level_hash) return staged;
    return named_or_hex(corpus, type_folder, name, hash);
}

std::vector<fs::path> data_folder_files(const fs::path& corpus, std::string_view type_folder) {
    const std::optional<DataOverlay> overlay = overlay_for(corpus);
    std::map<std::string, fs::path> by_name;
    std::error_code ec;
    for (const fs::directory_entry& entry : fs::directory_iterator(corpus / std::string(type_folder), ec)) {
        if (entry.is_regular_file(ec) && entry.path().extension() == ".bin") by_name[path_utf8(entry.path().filename())] = entry.path();
    }
    if (overlay) {
        const foundation::HexKey own(overlay->level_hash, foundation::kStemBin);
        std::erase_if(by_name, [&](const auto& entry) { return own.spells(entry.first); });
        std::size_t staged = 0;
        for (const fs::directory_entry& entry : fs::directory_iterator(overlay->files_root / std::string(type_folder), ec)) {
            if (!entry.is_regular_file(ec) || entry.path().extension() != ".bin") continue;
            by_name[path_utf8(entry.path().filename())] = entry.path();
            ++staged;
        }
        if (staged > 0) count_read(*overlay, type_folder, staged);
    }
    std::vector<fs::path> files;
    files.reserve(by_name.size());
    for (auto& [name, path] : by_name) files.push_back(std::move(path));
    std::ranges::sort(files);
    return files;
}

namespace {

std::size_t add_folder_files(const fs::path& dir, std::unordered_map<u64, fs::path>& out, std::size_t* named, bool replace) {
    std::size_t     files = 0;
    std::error_code ec;
    for (const fs::directory_entry& entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const std::string stem = path_utf8(entry.path().stem());
        u64               key = 0;
        if (!hex_stem_value(stem, key)) {
            key = static_cast<u64>(rad_hash(stem));
            if (named) ++*named;
        }
        if (replace) out.insert_or_assign(key, entry.path());
        else out.emplace(key, entry.path());
        ++files;
    }
    return files;
}

}  // namespace

u64 data_name_key(std::string_view stem) {
    u64 value = 0;
    return hex_stem_value(stem, value) ? value : static_cast<u64>(rad_hash(stem));
}

std::unordered_map<u64, fs::path> data_folder_index(const fs::path& dir, std::size_t* named) {
    std::unordered_map<u64, fs::path> out;
    add_folder_files(dir, out, named, false);
    const std::optional<DataOverlay> overlay = overlay_for(dir.parent_path());
    if (!overlay) return out;
    out.erase(overlay->level_hash);
    const std::string folder = path_utf8(dir.filename());
    const u64         folder_key = data_name_key(folder);
    std::size_t       staged = 0;
    std::error_code   ec;
    for (const fs::directory_entry& entry : fs::directory_iterator(overlay->files_root, ec)) {
        if (entry.is_directory(ec) && data_name_key(path_utf8(entry.path().filename())) == folder_key)
            staged += add_folder_files(entry.path(), out, named, true);
    }
    if (staged > 0) count_read(*overlay, folder, staged);
    return out;
}

DataOverlayClaim::DataOverlayClaim(DataOverlayClaim&& other) noexcept
    : mine_(std::exchange(other.mine_, std::nullopt)), before_(std::exchange(other.before_, std::nullopt)) {}

DataOverlayClaim& DataOverlayClaim::operator=(DataOverlayClaim&& other) noexcept {
    if (this != &other) {
        release();
        mine_ = std::exchange(other.mine_, std::nullopt);
        before_ = std::exchange(other.before_, std::nullopt);
    }
    return *this;
}

DataOverlayClaim::~DataOverlayClaim() { release(); }

void DataOverlayClaim::install(DataOverlay overlay) {
    const std::lock_guard held(g_lock);
    if (!mine_) before_ = g_overlay;
    mine_ = overlay;
    if (g_overlay != overlay) {
        g_overlay = std::move(overlay);
        g_reads.clear();
    }
}

void DataOverlayClaim::release() {
    if (!mine_) return;
    const std::lock_guard held(g_lock);
    if (g_overlay == mine_ && before_ != mine_) {
        g_overlay = before_;
        g_reads.clear();
    }
    mine_.reset();
    before_.reset();
}

std::map<std::string, std::size_t, std::less<>> data_overlay_reads() {
    const std::lock_guard held(g_lock);
    return g_reads;
}

}  // namespace echo

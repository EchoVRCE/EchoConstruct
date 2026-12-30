#include "map_loader.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <fstream>

#include <echo/distribution/kfclvl_format.hpp>

#include "command_line.hpp"
#include "long_path.hpp"
#include "miniz.h"
#include "sha256.hpp"

#include <echo/distribution/nevr_layout.hpp>
#include "stock_levels.hpp"

namespace echo::maploader {
namespace {

constexpr std::size_t kMaxManifestJsonBytes = 16u << 20;
// Unpacked. The largest maps so far take about a tenth of it.
constexpr std::uint64_t kMaxPackageManifestBytes = 128ull << 20;
constexpr std::uint64_t kMaxMapBytes = 16ull << 30;
constexpr std::uint64_t kDiskReserveBytes = 512ull << 20;   // what unpacking a map leaves free
constexpr std::wstring_view kStalePreviewPrefix = L"mpl_editor_preview";
// In the cache folder. A map name can't hold a dot, so no map's own files are unpacked here.
constexpr std::wstring_view kScriptCopiesDirName = L".game_scripts";
// In each map's cache folder: which map file it was unpacked from.
constexpr std::wstring_view kCacheRecordName = L"map.txt";
// In a cache folder of the loaders before 1.0.0, which were called after the map.
constexpr std::wstring_view kOldStampName = L"stamp.txt";
constexpr std::size_t       kCacheFolderChars = 16;   // of the 64 of the map file's SHA-256

std::string to_utf8(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0,
                                      nullptr, nullptr);
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr,
                        nullptr);
    return out;
}

std::wstring to_wide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

bool iequals(std::wstring_view a, std::wstring_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::towlower(a[i]) != std::towlower(b[i])) return false;
    }
    return true;
}

char lower(char c) noexcept { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c; }
bool is_sep(char c) noexcept { return c == '/' || c == '\\'; }
bool is_hex(char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

// Case-insensitive: the directory right before the leaf is `name`.
bool parent_dir_is(const char* path, std::size_t leaf, std::string_view name) {
    if (leaf < name.size() + 1) return false;
    const std::size_t start = leaf - 1 - name.size();
    for (std::size_t i = 0; i < name.size(); ++i) {
        if (lower(path[start + i]) != name[i]) return false;
    }
    return start == 0 || is_sep(path[start - 1]);
}

bool file_size_is(const std::wstring& path, std::uint64_t size) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(long_path(path).c_str(), GetFileExInfoStandard, &fad)) return false;
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return false;
    return (std::uint64_t{fad.nFileSizeHigh} << 32 | fad.nFileSizeLow) == size;
}

bool exists(const std::wstring& path) { return GetFileAttributesW(long_path(path).c_str()) != INVALID_FILE_ATTRIBUTES; }

void create_parent_dirs(const std::wstring& file) {
    for (std::size_t i = 3; i < file.size(); ++i) {
        if (file[i] == L'\\') CreateDirectoryW(long_path(file.substr(0, i)).c_str(), nullptr);
    }
}

bool game_can_open(const std::wstring& path, std::string& why) {
    if (path.size() <= kLongestGamePath) return true;
    why = "the game folder lies too deep: " + to_utf8(path) + " has " + std::to_string(path.size()) + " characters and the game can open " +
          std::to_string(kLongestGamePath) + "; move Echo VR into a folder with a shorter path";
    return false;
}

std::string because(DWORD error) {
    switch (error) {
        case ERROR_DISK_FULL:         return ": the disk is full";
        case ERROR_ACCESS_DENIED:     return ": Windows doesn't let the game write there";
        case ERROR_SHARING_VIOLATION: return ": another program has it open";
        default:                      return " (Windows error " + std::to_string(error) + ")";
    }
}

// Through a temporary file, so nobody ever reads half of it.
bool write_whole_file(const std::wstring& path, const void* data, std::size_t size, std::string& why) {
    const std::wstring temp = long_path(path + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp");
    HANDLE             h = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD              done = 0;
    bool               ok = h != INVALID_HANDLE_VALUE && WriteFile(h, data, static_cast<DWORD>(size), &done, nullptr) && done == size;
    DWORD              error = GetLastError();
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (ok) {
        ok = MoveFileExW(temp.c_str(), long_path(path).c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
        error = GetLastError();
    }
    if (ok) return true;
    DeleteFileW(temp.c_str());
    why = "cannot write " + to_utf8(path) + because(error);
    return false;
}

bool has_room(const std::wstring& folder, std::uint64_t bytes, std::string& why) {
    ULARGE_INTEGER free{};
    if (!GetDiskFreeSpaceExW(long_path(folder).c_str(), &free, nullptr, nullptr)) return true;   // the write says it then
    if (free.QuadPart >= bytes + kDiskReserveBytes) return true;
    why = "the disk has too little free space; it needs " + std::to_string((bytes + kDiskReserveBytes) >> 20) + " MB";
    return false;
}

// The engine's name hash: CRC-64, letters folded, bytes from 0x80 on with their sign.
std::uint64_t name_hash(std::string_view name) {
    std::uint64_t hash = ~0ull;
    for (const char c : name) {
        std::uint64_t folded = 0;
        for (int bit = 7; bit >= 0; --bit) folded = ((hash >> 56 >> bit & 1 ? folded ^ 0x95AC9329AC4BC9B5ull : folded) << 1);
        hash = static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<signed char>(lower(c)))) ^ folded ^ hash << 8;
    }
    return hash;
}

struct ExtractSink {
    HANDLE        file;
    std::uint64_t most;   // the size the map lists
    Sha256        sha;
    std::uint64_t written = 0;
    DWORD         error = ERROR_SUCCESS;   // of a write that failed
};

size_t write_extracted(void* opaque, mz_uint64 offset, const void* data, size_t n) {
    auto* sink = static_cast<ExtractSink*>(opaque);
    if (offset != sink->written || n > 0xFFFFFFFFu || n > sink->most - sink->written) return 0;
    DWORD done = 0;
    if (!WriteFile(sink->file, data, static_cast<DWORD>(n), &done, nullptr) || done != n) {
        sink->error = GetLastError();
        return 0;
    }
    sink->sha.update(data, n);
    sink->written += n;
    return n;
}

size_t read_at(void* opaque, mz_uint64 offset, void* dst, size_t n) {
    if (n > 0xFFFFFFFFu) return 0;
    OVERLAPPED at{};
    at.Offset = static_cast<DWORD>(offset);
    at.OffsetHigh = static_cast<DWORD>(offset >> 32);
    DWORD got = 0;
    return ReadFile(static_cast<HANDLE>(opaque), dst, static_cast<DWORD>(n), &got, &at) ? got : 0;
}

// A .kfclvl opened through Win32 reads: the tree's miniz is built with MINIZ_NO_STDIO, and a wide
// path reaches CreateFileW unconverted.
class ZipReader {
public:
    explicit ZipReader(const std::wstring& path) {
        file_ = CreateFileW(long_path(path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
        LARGE_INTEGER size{};
        if (file_ == INVALID_HANDLE_VALUE || !GetFileSizeEx(file_, &size)) return;
        zip_.m_pRead = read_at;
        zip_.m_pIO_opaque = file_;
        open_ = mz_zip_reader_init(&zip_, static_cast<mz_uint64>(size.QuadPart), 0);
    }
    ~ZipReader() {
        if (open_) mz_zip_reader_end(&zip_);
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
    }
    ZipReader(const ZipReader&) = delete;
    ZipReader& operator=(const ZipReader&) = delete;

    bool open() const noexcept { return open_; }
    mz_zip_archive* get() noexcept { return &zip_; }

    // The member's bytes, when there are exactly as many as `to` holds.
    bool read(const std::string& member, std::span<std::uint8_t> to) {
        const int index = open_ ? mz_zip_reader_locate_file(&zip_, member.c_str(), nullptr, 0) : -1;
        mz_zip_archive_file_stat stat{};
        return index >= 0 && mz_zip_reader_file_stat(&zip_, static_cast<mz_uint>(index), &stat) && stat.m_uncomp_size == to.size() &&
               mz_zip_reader_extract_to_mem(&zip_, static_cast<mz_uint>(index), to.data(), to.size(), 0);
    }

private:
    HANDLE         file_ = INVALID_HANDLE_VALUE;
    mz_zip_archive zip_{};
    bool           open_ = false;
};

// Reads manifest.json and checks the central directory holds every member it lists. A file of
// another format sets `wrong_format`: its refusal is also an in-game notice (M5).
bool read_map(const std::wstring& path, InstalledMap& out, std::string& why, bool& wrong_format) {
    ZipReader reader(path);
    if (!reader.open()) {
        why = "not a readable zip";
        return false;
    }
    mz_zip_archive& zip = *reader.get();
    bool ok = false;
    const int manifest_index = mz_zip_reader_locate_file(&zip, "manifest.json", nullptr, 0);
    mz_zip_archive_file_stat stat{};
    if (manifest_index < 0 || !mz_zip_reader_file_stat(&zip, static_cast<mz_uint>(manifest_index), &stat)) {
        why = "manifest.json is missing";
    } else if (stat.m_uncomp_size > kMaxManifestJsonBytes) {
        why = "manifest.json is larger than 16 MiB";
    } else {
        std::size_t size = 0;
        void* json = mz_zip_reader_extract_to_heap(&zip, static_cast<mz_uint>(manifest_index), &size, 0);
        if (json == nullptr) {
            why = "manifest.json could not be decompressed";
        } else {
            const std::string_view text(static_cast<const char*>(json), size);
            if (std::optional<std::string> sentence = wrong_format_refusal(out.file_name, text)) {
                why = std::move(*sentence);
                wrong_format = true;
            } else {
                ok = parse_map_manifest(text, out.manifest, why);
            }
            mz_free(json);
        }
    }
    const std::string package_manifests = std::string(kfclvl::kOverlayPlatformDir) + "manifests/";
    std::uint64_t     room = kMaxMapBytes;
    for (std::size_t i = 0; ok && i < out.manifest.members.size(); ++i) {
        const MemberInfo& m = out.manifest.members[i];
        if (m.size > room || (m.size > kMaxPackageManifestBytes && m.path.starts_with(package_manifests))) {
            why = "its files take more space than a map may use";
            ok = false;
            break;
        }
        room -= m.size;
        const int index = mz_zip_reader_locate_file(&zip, m.path.c_str(), nullptr, 0);
        mz_zip_archive_file_stat ms{};
        if (index < 0 || !mz_zip_reader_file_stat(&zip, static_cast<mz_uint>(index), &ms)) {
            why = "member \"" + m.path + "\" is listed but not in the archive";
            ok = false;
        } else if (ms.m_uncomp_size != m.size) {
            why = "member \"" + m.path + "\" has " + std::to_string(ms.m_uncomp_size) +
                  " bytes, manifest.json says " + std::to_string(m.size);
            ok = false;
        } else if (ms.m_method != kfclvl::kMethodStore && ms.m_method != kfclvl::kMethodDeflate) {
            why = "member \"" + m.path + "\" uses zip method " + std::to_string(ms.m_method);
            ok = false;
        }
    }
    return ok && check_stock_levels(out.manifest, kStockLevels, why);
}

const StockLevel* stock_level(std::uint64_t hash) {
    for (const StockLevel& s : kStockLevels) {
        if (s.hash == hash) return &s;
    }
    return nullptr;
}

const StockLevel* stock_level_named(std::wstring_view name) {
    for (const StockLevel& s : kStockLevels) {
        if (iequals(name, to_wide(s.name))) return &s;
    }
    return nullptr;
}

std::string level_label(const InstalledMap& map) {
    const StockLevel* s = stock_level(map.manifest.level_hash);
    return s ? std::string(s->name) : map.manifest.name;
}

const char* scope_name(Scope scope) {
    switch (scope) {
        case Scope::Play:    return "play";
        case Scope::Load:    return "load";
        case Scope::Process: return "process";
    }
    return "?";
}

std::array<std::uint8_t, 32> sha_bytes(std::string_view hex) {
    std::array<std::uint8_t, 32> out{};
    const auto nibble = [](char c) -> std::uint8_t {
        if (c >= '0' && c <= '9') return static_cast<std::uint8_t>(c - '0');
        if (c >= 'a' && c <= 'f') return static_cast<std::uint8_t>(c - 'a' + 10);
        if (c >= 'A' && c <= 'F') return static_cast<std::uint8_t>(c - 'A' + 10);
        return 0;
    };
    for (std::size_t i = 0; i < out.size() && 2 * i + 1 < hex.size(); ++i) {
        out[i] = static_cast<std::uint8_t>(nibble(hex[2 * i]) << 4 | nibble(hex[2 * i + 1]));
    }
    return out;
}

bool is_file(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(long_path(path).c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

}  // namespace

std::wstring maps_folder(const std::wstring& root) {
    if (root.empty()) return {};
    return root + L"\\" + std::wstring(kfclvl::kMapsDirName);
}

void MapLoader::ensure_maps_folder() const {
    // A fresh root has no maps folder until the editor's first export; making it here shows players where
    // maps go. Failing is harmless: there is simply nothing to load.
    if (exists(options_.maps_dir)) return;
    if (CreateDirectoryW(long_path(options_.maps_dir).c_str(), nullptr)) {
        say("loader.maps folder " + to_utf8(options_.maps_dir) + " was missing; created it (empty)");
    } else {
        say("loader.maps folder " + to_utf8(options_.maps_dir) + " is missing and could not be created (Windows error " +
            std::to_string(GetLastError()) + "); no map is loaded");
    }
}

void MapLoader::say(const std::string& line) const {
    if (log_) log_(line);
}

void MapLoader::notify(std::wstring line) const {
    if (notice_) notice_(std::move(line));
}

void MapLoader::refuse_level(std::uint64_t level_hash, const std::string& why) {
    if (level_hash == 0 || stock_level(level_hash)) return;
    std::lock_guard lock(refused_levels_mutex_);
    refused_levels_.emplace(level_hash, why);
}

std::optional<std::string> MapLoader::refusal_of(std::uint64_t level_hash) const {
    std::lock_guard lock(refused_levels_mutex_);
    const auto      it = refused_levels_.find(level_hash);
    return it == refused_levels_.end() ? std::nullopt : std::optional(it->second);
}

void MapLoader::index_maps(const std::wstring& dir) {
    const std::wstring ext = to_wide(kfclvl::kExtension);
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileExW((long_path(dir) + L"\\*" + ext).c_str(), FindExInfoBasic, &fd,
                                   FindExSearchNameMatch, nullptr, 0);
    if (find == INVALID_HANDLE_VALUE) {
        say("loader.maps none installed in " + to_utf8(dir));
        return;
    }
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const std::wstring name = fd.cFileName;
        if (name.size() <= ext.size() || !iequals(name.substr(name.size() - ext.size()), ext)) continue;

        InstalledMap map;
        map.file_name = to_utf8(name);
        MapFile file;
        file.path = dir + L"\\" + name;
        file.size = std::uint64_t{fd.nFileSizeHigh} << 32 | fd.nFileSizeLow;
        file.mtime = std::uint64_t{fd.ftLastWriteTime.dwHighDateTime} << 32 | fd.ftLastWriteTime.dwLowDateTime;

        const std::wstring stem = name.substr(0, name.size() - ext.size());
        std::string why;
        bool wrong_format = false;
        if (!read_map(file.path, map, why, wrong_format)) {
            // An older editor left its live-preview map here; nothing installs or reads it now.
            if (wrong_format && iequals(name.substr(0, kStalePreviewPrefix.size()), kStalePreviewPrefix)) {
                say("loader.map.stale_preview " + map.file_name + ": an older editor's preview map, ignored (" + why + ")");
                continue;
            }
            say("loader.map.refused " + map.file_name + ": " + why);
            if (wrong_format) notify(to_wide(why));
            const std::string sentence = wrong_format ? why : map.file_name + " can't be played: " + why + ".";
            refuse_level(name_hash(to_utf8(stem)), sentence);   // a map file is called after its level
            refuse_level(map.manifest.level_hash, sentence);
            continue;
        }
        if (const std::optional<std::string> refusal = gate_.refusal(map.file_name, map.manifest)) {
            say("loader.map.refused " + *refusal);
            notify(to_wide(*refusal));
            refuse_level(map.manifest.level_hash, *refusal);
            continue;
        }
        if (!iequals(stem, to_wide(map.manifest.name))) {
            const std::string wanted = "the file must be named " + map.manifest.name + std::string(kfclvl::kExtension);
            say("loader.map.refused " + map.file_name + ": " + wanted);
            refuse_level(map.manifest.level_hash, map.file_name + " can't be played: " + wanted + ".");
            continue;
        }
        // manifest.json's role is a claim: a script replacing a stock one is an override whatever it
        // says, or a map that is not live would swap the stock gamemode out of every session.
        for (ScriptInfo& s : map.manifest.scripts) {
            if (s.kind == ScriptKind::Program) {
                s.is_override = kfclvl::find_game_script(options_.game_scripts, s.asset) != nullptr;
                continue;
            }
            if (s.kind != ScriptKind::Dll || s.is_override || options_.stock_scripts.empty()) continue;
            if (is_file(options_.stock_scripts + L"\\" + to_wide(hash16(s.asset)) + L".dll")) {
                s.is_override = true;
                say("loader.map.relabelled " + map.file_name + " script " + hash16(s.asset) +
                    ": labelled \"add\" but a stock script has this hash; it is an override, served "
                    "only while this map is live");
            }
        }
        const MapManifest& mf = map.manifest;
        for (const std::string& key : mf.unknown_keys) say("loader.manifest.unknown_key " + key + " map=" + map.file_name);
        std::size_t override_scripts = 0;
        for (const ScriptInfo& s : mf.scripts) override_scripts += s.is_override ? 1 : 0;
        say("loader.map.indexed " + map.file_name + " name=" + mf.name + " level=0x" + hash16(mf.level_hash) +
            " adds=0x" + hash16(mf.adds->hash) + " rows=" + std::to_string(mf.adds->rows.size()) +
            " overrides=" + std::to_string(mf.override_entries.size()) +
            " config_redirects=" + std::to_string(mf.config_redirects.size()) +
            " scripts=" + std::to_string(mf.scripts.size()) + " (override " + std::to_string(override_scripts) + ")");
        maps_.push_back(std::move(map));
        files_.push_back(std::move(file));
    } while (FindNextFileW(find, &fd));
    FindClose(find);
}

void MapLoader::drop_shadowed_maps() {
    std::vector<PickCandidate> candidates;
    for (const InstalledMap& m : maps_) candidates.push_back({m.file_name, m.manifest.level_hash});
    std::vector<bool> lost(maps_.size(), false);
    for (const ShadowedMap& s : pick_one_per_level(candidates)) {
        const InstalledMap& winner = maps_[s.winner];
        const InstalledMap& loser = maps_[s.loser];
        say(shadowed_line(level_label(winner), winner.file_name, loser.file_name));
        notify(to_wide(loser.file_name + " and " + winner.file_name + " are both installed for the level " +
                       level_label(winner) + ". Only " + winner.file_name + " is used; remove the other one "
                       "from the maps folder to stop this message."));
        lost[s.loser] = true;
    }

    std::vector<std::size_t> order;
    for (std::size_t i = 0; i < maps_.size(); ++i) {
        if (!lost[i]) order.push_back(i);
    }
    // FindFirstFile's order is the file system's; map indices (and Process-scoped precedence) must not be.
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        return kfclvl::format2::pick_precedes(to_wide(maps_[a].file_name), to_wide(maps_[b].file_name));
    });
    std::vector<InstalledMap> maps;
    std::vector<MapFile>      files;
    for (std::size_t i : order) {
        maps.push_back(std::move(maps_[i]));
        files.push_back(std::move(files_[i]));
    }
    maps_ = std::move(maps);
    files_ = std::move(files);
}

void MapLoader::build_session(std::string_view level_arg) {
    std::size_t rows = 0, armed = 0;
    redirects_.clear();
    redirects_.resize(maps_.size());
    std::vector<MapRedirects*> pointers(maps_.size(), nullptr);
    for (std::size_t i = 0; i < maps_.size(); ++i) {
        const MapManifest& mf = maps_[i].manifest;
        const std::span<const OwnName> own_names = arbitration_.own_names(i);
        if (mf.override_entries.empty() && mf.config_redirects.empty() && own_names.empty() &&
            !arbitration_.has_live_scripts(mf)) continue;

        const auto before = [](const auto& r, const std::pair<std::uint64_t, std::uint64_t>& k) {
            return std::pair(r.type, r.name) < k;
        };
        std::vector<OverrideRow> map_rows;
        map_rows.reserve(mf.override_entries.size() + own_names.size());
        const auto lead = [&](std::uint64_t type, std::uint64_t name, std::uint64_t alias) {
            // The parser guarantees (type, alias) is an adds row, and adds rows are sorted.
            const auto& adds = mf.adds->rows;
            const std::pair key(type, alias);
            const auto it = std::lower_bound(adds.begin(), adds.end(), key, before);
            const auto own = std::lower_bound(own_names.begin(), own_names.end(), key, before);
            const bool renamed = own != own_names.end() && std::pair(own->type, own->name) == key;
            map_rows.push_back({type, name, renamed ? own->own : alias, sha_bytes(it->sha256)});
        };
        for (const kfclvl::format2::OverrideEntry& e : mf.override_entries) lead(e.type, e.name, e.alias);
        for (const OwnName& n : own_names) lead(n.type, n.name, n.name);
        rows += map_rows.size();
        ++armed;
        redirects_[i] = std::make_unique<MapRedirects>(i, std::move(map_rows), mf.config_redirects);
        pointers[i] = redirects_[i].get();
    }
    say("loader.override.armed " + std::to_string(rows) + " rows in " + std::to_string(armed) + " maps");

    std::optional<std::size_t> prearm;
    if (!level_arg.empty()) {
        const std::wstring wanted = to_wide(level_arg);
        const StockLevel*  named = stock_level_named(wanted);
        for (std::size_t i = 0; i < maps_.size() && !prearm; ++i) {
            const MapManifest& mf = maps_[i].manifest;
            if (iequals(to_wide(mf.name), wanted) || (named && named->hash == mf.level_hash)) prearm = i;
        }
        if (prearm) {
            const StockLevel* stock = stock_level(maps_[*prearm].manifest.level_hash);
            if (stock && stock->scope != Scope::Play) {
                say("loader.session no pre-arm: -level " + std::string(level_arg) + " names " +
                    maps_[*prearm].file_name + ", which is " + scope_name(stock->scope) + "-scoped");
                prearm.reset();
            } else {
                say("loader.session pre-arm " + maps_[*prearm].file_name + " (-level " + std::string(level_arg) + ")");
            }
        } else {
            say("loader.session no pre-arm: -level " + std::string(level_arg) + " is not an installed map");
        }
    }
    for (const InstalledMap& m : maps_) {
        if (const StockLevel* stock = stock_level(m.manifest.level_hash)) {
            say("loader.map.replaces_stock " + m.file_name + " " + std::string(stock->name) +
                " scope=" + scope_name(stock->scope));
        }
    }
    session_ = std::make_unique<LevelSession>(maps_, std::move(pointers), kStockLevels, prearm, live_, log_);

    for (std::size_t m = 0; m < maps_.size(); ++m) {
        if (!arbitration_.add_accepted(m)) adds_failed(m);
    }
    for (std::size_t m : arbitration_.add_order()) {
        const StockLevel* stock = stock_level(maps_[m].manifest.level_hash);
        const bool process_scoped = stock && stock->scope == Scope::Process;
        mounts_at_root_[m] = m == prearm || process_scoped;
        // mounts_at: its own level's load or the root's, whichever comes first (mnu_master loads before the root).
        const bool replaces_root = stock && maps_[m].manifest.level_hash == kGlobalRootLevel;
        say("loader.plan.mount " + maps_[m].file_name +
            (m == prearm         ? " at r14_glb_global_root (pre-armed)"
             : replaces_root     ? " at r14_glb_global_root (process-scoped)"
             : process_scoped    ? " at " + std::string(stock->name) +
                                    " or r14_glb_global_root, whichever loads first (process-scoped)"
                                 : std::string(" at its own level load")));
    }
}

namespace {

void remove_tree(const std::wstring& folder) {
    const std::wstring dir = long_path(folder);
    const DWORD        attributes = GetFileAttributesW(dir.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) return;
    if (attributes & FILE_ATTRIBUTE_REPARSE_POINT) {   // what a link leads to is not ours
        RemoveDirectoryW(dir.c_str());
        return;
    }
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..") continue;
            const std::wstring path = dir + L"\\" + name;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                remove_tree(path);
            } else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                RemoveDirectoryW(path.c_str());
            } else {
                SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(path.c_str());
            }
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }
    RemoveDirectoryW(dir.c_str());
}

// The lowercase stems of the .kfclvl files in `dir`.
void add_map_stems(const std::wstring& dir, std::vector<std::wstring>& stems) {
    const std::wstring ext(kfclvl::kExtension.begin(), kfclvl::kExtension.end());
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileW((long_path(dir) + L"\\*" + ext).c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        std::wstring stem = fd.cFileName;
        if (stem.size() <= ext.size()) continue;
        stem.resize(stem.size() - ext.size());
        for (wchar_t& c : stem) c = static_cast<wchar_t>(std::towlower(c));
        stems.push_back(std::move(stem));
    } while (FindNextFileW(find, &fd));
    FindClose(find);
}

}  // namespace

std::wstring MapLoader::cache_root() const { return options_.root + L"\\" + std::wstring(kfclvl::kCacheDirName); }

// map.txt is "<size> <time> <SHA-256> <map name>", all of the map file. Its folder is called after a part of that SHA-256.
std::optional<MapLoader::CacheRecord> MapLoader::read_cache_record(const std::wstring& folder) const {
    if (folder.size() != kCacheFolderChars) return std::nullopt;
    HANDLE h = CreateFileW(long_path(cache_root() + L"\\" + folder + L"\\" + std::wstring(kCacheRecordName)).c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return std::nullopt;
    char       text[256];
    DWORD      got = 0;
    const bool read = ReadFile(h, text, sizeof text, &got, nullptr) != 0;
    CloseHandle(h);

    constexpr std::size_t kSha = 64;
    const std::string     line(text, read ? got : 0);
    const std::size_t     stamp_end = line.find(' ', line.find(' ') + 1);
    if (stamp_end == std::string::npos || line.size() < stamp_end + kSha + 3 || line[stamp_end + 1 + kSha] != ' ') return std::nullopt;
    CacheRecord       record{folder, line.substr(0, stamp_end), line.substr(stamp_end + 1, kSha), line.substr(stamp_end + kSha + 2)};
    const std::size_t part = record.sha256.find(to_utf8(folder));
    if (part == std::string::npos || part % kCacheFolderChars != 0) return std::nullopt;
    return record;
}

// What was unpacked from a map that is no longer installed or test-staged, or from a file that was replaced since, is
// dead weight. A test launch deletes nothing.
void MapLoader::read_cache(bool prune) {
    std::vector<std::wstring> stems;
    add_map_stems(options_.maps_dir, stems);
    add_map_stems(options_.maps_dir + L"\\" + std::wstring(kfclvl::format2::kTestMapsDirName), stems);
    const std::wstring cache = cache_root();
    WIN32_FIND_DATAW   fd;
    HANDLE             find = FindFirstFileW((long_path(cache) + L"\\*").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return;
    std::vector<std::wstring>                         older;
    std::vector<std::pair<std::wstring, std::string>> dead;
    do {
        const std::wstring name = fd.cFileName;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || name == L"." || name == L".." || name == kScriptCopiesDirName) continue;
        std::optional<CacheRecord> record = read_cache_record(name);
        std::wstring               map = record ? to_wide(record->map) : name;
        for (wchar_t& c : map) c = static_cast<wchar_t>(std::towlower(c));
        std::string why;
        if (std::find(stems.begin(), stems.end(), map) == stems.end()) {
            why = "its map is no longer installed";
        } else if (record) {
            for (std::size_t i = 0; i < maps_.size(); ++i) {
                if (maps_[i].manifest.name == record->map && files_[i].stamp() != record->stamp) why = "its map was replaced";
            }
        } else if (is_file(cache + L"\\" + name + L"\\" + std::wstring(kOldStampName))) {
            why = "of the older kind";
            older.push_back(name);
        }
        if (prune && !why.empty()) dead.emplace_back(name, std::move(why));
        else if (record) cache_records_.push_back(std::move(*record));
    } while (FindNextFileW(find, &fd));
    FindClose(find);
    for (const std::wstring& name : older) adopt_older_cache(name);
    for (const auto& [name, why] : dead) {
        remove_tree(cache + L"\\" + name);
        say("loader.cache.pruned " + to_utf8(name) + ": " + why + (exists(cache + L"\\" + name) ? ", but some files are in use" : ""));
    }
}

// EVR-Runtime's downloads, and the loaders before 1.0.0, unpack to cache\<map name>\<SHA-256> and write "<size> <time>
// <SHA-256>" of the map file into stamp.txt beside it. Those files move: unpacking a large map again on the way into its
// level takes so long that the game's watchdog ends the game.
void MapLoader::adopt_older_cache(const std::wstring& name) {
    constexpr std::size_t kSha = 64;
    const std::wstring    from = cache_root() + L"\\" + name;
    for (std::size_t i = 0; i < maps_.size(); ++i) {
        if (to_wide(maps_[i].manifest.name) != name) continue;
        std::ifstream in(std::filesystem::path(long_path(from + L"\\" + std::wstring(kOldStampName))), std::ios::binary);
        std::string   size, time, sha256;
        in >> size >> time >> sha256;
        if (size + " " + time != files_[i].stamp() || sha256.size() != kSha ||
            sha256.find_first_not_of("0123456789abcdef") != std::string::npos) continue;
        files_[i].sha256 = sha256;
        std::string why;
        if (!claim_cache_folder(i, why)) continue;
        const std::wstring overlay = L"\\overlay";
        if (MoveFileExW(long_path(from + L"\\" + to_wide(sha256) + overlay).c_str(), long_path(files_[i].cache_folder + overlay).c_str(), 0)) {
            say("loader.cache.adopted " + maps_[i].file_name);
        }
    }
}

// Gives the map file its own cache folder. When two files' hashes begin alike, map.txt tells them apart by the whole
// hash, and the later one takes the next part of its own.
bool MapLoader::claim_cache_folder(std::size_t map, std::string& why) {
    MapFile&          f = files_[map];
    const std::string line = f.stamp() + " " + f.sha256 + " " + maps_[map].manifest.name;
    for (std::size_t part = 0; part < f.sha256.size(); part += kCacheFolderChars) {
        const std::wstring         folder = to_wide(f.sha256.substr(part, kCacheFolderChars));
        const std::wstring         dir = cache_root() + L"\\" + folder;
        const std::wstring         record_file = dir + L"\\" + std::wstring(kCacheRecordName);
        std::optional<CacheRecord> there = read_cache_record(folder);
        if (there && there->sha256 != f.sha256) continue;
        if (!there) {
            remove_tree(dir);   // nothing says what these files were unpacked from
            if (exists(dir)) continue;
            create_parent_dirs(record_file);
        }
        if (!write_whole_file(record_file, line.data(), line.size(), why)) {
            there = read_cache_record(folder);   // another game process may have been first
            if (!there || there->sha256 != f.sha256) return false;
        }
        f.cache_folder = dir;
        return true;
    }
    why = "its folders in " + to_utf8(cache_root()) + " are in use; close every Echo VR and try again";
    return false;
}

void MapLoader::start(const LoaderOptions& options, LogSink log, NoticeSink notice) {
    options_ = options;
    log_ = std::move(log);
    notice_ = std::move(notice);
    say("loader.root " + to_utf8(options_.root));
    // Made new at every start; a copy that another running game holds open stays.
    const std::wstring cache = cache_root();
    const std::wstring copies = cache + L"\\" + std::wstring(kScriptCopiesDirName);
    if (!options_.root.empty()) remove_tree(copies);
    // EVR-Runtime's maps and downloads count whichever loader this is. Its releases (plugins\versions) hold no maps.
    const std::wstring plugins = options_.stock_scripts + L"\\..\\plugins";
    gate_.configure({options_.stock_scripts, copies, {cache, options_.maps_dir, plugins + L"\\echomaps", plugins + L"\\cdn"},
                     options_.game_scripts, options_.reviewed_dlls});

    // D11: a test launch (Build & Play, ECHOMAPS_TESTMAP=1) sees only the map under test, so no installed
    // map alters the test and a test build never becomes an installed replacement.
    const bool test_launch = options_.testmap;
    if (options_.maps_dir.empty()) {
        say("loader.maps no maps folder: the loader has no root, so no map is loaded");
    } else {
        ensure_maps_folder();
        std::wstring dir = options_.maps_dir;
        if (test_launch) dir += L"\\" + std::wstring(kfclvl::format2::kTestMapsDirName);
        say("loader.maps folder " + to_utf8(dir) + (test_launch ? " (testmap)" : ""));
        index_maps(dir);
        read_cache(!test_launch);
    }
    drop_shadowed_maps();
    refused_maps_.assign(maps_.size(), false);
    mount_tried_.assign(maps_.size(), false);
    mounts_at_root_.assign(maps_.size(), false);

    arbitration_ = Arbitration(maps_);
    for (const InstalledMap& m : maps_) refused_levels_.erase(m.manifest.level_hash);   // another file has it, whole
    for (const Arbitration::Refusal& r : arbitration_.refusals()) {
        say("loader.plan.refused " + maps_[r.map].file_name + ": " + r.why +
            "; this map's adds are not mounted and its level will not load");
        const std::string sentence = maps_[r.map].file_name + " can't be played: its " + r.why + ". Leave only one of the two installed.";
        notify(to_wide(sentence));
        refuse_level(maps_[r.map].manifest.level_hash, sentence);
    }
    for (std::size_t m = 0; m < maps_.size(); ++m) {
        if (const std::size_t names = arbitration_.own_names(m).size()) {
            say("loader.plan.own_names " + maps_[m].file_name + ": " + std::to_string(names) +
                " added resources share a name with another map's and get one of their own");
        }
    }
    std::string order;
    for (std::size_t m : arbitration_.add_order()) order += (order.empty() ? "" : ", ") + maps_[m].file_name;
    say("loader.plan.adds " + std::to_string(arbitration_.add_order().size()) + " of " +
        std::to_string(maps_.size()) + " maps: " + (order.empty() ? "-" : order));
    if (maps_.empty()) return;

    // What is installed, by content address (NEVR 3.4): the host's run log records it from these lines.
    for (std::size_t m = 0; m < maps_.size(); ++m) {
        const MapManifest& mf = maps_[m].manifest;
        const bool         hashed = ensure_file_sha(m);
        say("loader.map.identity map_id=" + std::string(nevr_layout::kLocalMapIdPrefix) + mf.name +
            " version=" + (mf.version.empty() ? std::string("-") : mf.version) +
            " sha256=" + (hashed ? files_[m].sha256 : std::string("unavailable")) + " level_hash=" + hash16(mf.level_hash));
    }

    const std::vector<std::wstring> args = split_command_line(options_.command_line);
    std::string level_arg;
    for (std::size_t i = 0; i + 1 < args.size(); ++i) {
        if (iequals(args[i], L"-level")) level_arg = to_utf8(args[i + 1]);
    }
    build_session(level_arg);
}

std::optional<std::size_t> MapLoader::find_map_by_level(std::uint64_t level_hash) const {
    for (std::size_t i = 0; i < maps_.size(); ++i) {
        if (maps_[i].manifest.level_hash == level_hash && arbitration_.add_accepted(i)) return i;
    }
    return std::nullopt;
}

namespace {

struct EnginePath {
    PathKind      kind{};
    std::uint64_t hash{};
    std::string   member;   // the zip member of that name
};

// A path the engine asks for, when it names a package file or a script.
std::optional<EnginePath> parse_engine_path(const char* path) {
    std::size_t len = 0;
    while (path[len] != '\0') ++len;
    std::size_t leaf = len;
    while (leaf > 0 && !is_sep(path[leaf - 1])) --leaf;
    const std::size_t leaf_len = len - leaf;
    if (leaf_len < 16) return std::nullopt;
    for (std::size_t i = 0; i < 16; ++i) {
        if (!is_hex(path[leaf + i])) return std::nullopt;
    }

    EnginePath out;
    if (leaf_len == 16 && parent_dir_is(path, leaf, "manifests")) {
        out.kind = PathKind::Manifest;
        out.member = std::string(kfclvl::kOverlayPlatformDir) + "manifests/";
    } else if (leaf_len > 17 && path[leaf + 16] == '_' && parent_dir_is(path, leaf, "packages")) {
        for (std::size_t i = leaf + 17; i < len; ++i) {
            if (path[i] < '0' || path[i] > '9') return std::nullopt;
        }
        out.kind = PathKind::Package;
        out.member = std::string(kfclvl::kOverlayPlatformDir) + "packages/";
    } else if (leaf_len == 20 && lower(path[leaf + 16]) == '.' && lower(path[leaf + 17]) == 'd' &&
               lower(path[leaf + 18]) == 'l' && lower(path[leaf + 19]) == 'l' &&
               parent_dir_is(path, leaf, "scripts")) {
        out.kind = PathKind::Script;
        out.member = std::string(kfclvl::kOverlayScriptsDir);
    } else {
        return std::nullopt;
    }
    parse_hash16(std::string_view(path + leaf, 16), out.hash);
    for (std::size_t i = leaf; i < len; ++i) out.member += lower(path[i]);
    return out;
}

}  // namespace

const ScriptInfo* MapLoader::script_row(std::size_t map, std::uint64_t asset) const {
    const std::vector<ScriptInfo>& scripts = maps_[map].manifest.scripts;
    const auto row = std::find_if(scripts.begin(), scripts.end(), [&](const ScriptInfo& s) { return s.asset == asset; });
    return row == scripts.end() ? nullptr : &*row;
}

std::optional<MapLoader::Served> MapLoader::script_owner(std::uint64_t asset) const {
    if (const std::optional<std::size_t> adds = arbitration_.add_script_owner(asset)) {
        const ScriptInfo* row = script_row(*adds, asset);
        if (row == nullptr || !row->is_the_games_file()) return Served{*adds, false};
    }
    std::optional<Served> owner;
    std::uint32_t         best = 0;
    for (std::size_t m : arbitration_.live_script_claims(asset)) {
        const std::uint32_t rank = session_->live_rank(m);
        if (rank != 0 && (best == 0 || rank < best)) {
            best = rank;
            owner = Served{m, true};
        }
    }
    return owner;
}

std::string MapLoader::script_file(std::size_t map, std::uint64_t asset) {
    const ScriptInfo* script = script_row(map, asset);
    if (script == nullptr) return {};
    std::string                 why;
    std::optional<std::wstring> file;
    if (script->kind == ScriptKind::Dll) {
        const std::string unpacked = cached_member(map, std::string(kfclvl::kOverlayScriptsDir) + hash16(asset) + ".dll");
        if (unpacked.empty()) return {};
        file = gate_.reviewed_dll(to_wide(unpacked), why);
    } else {
        std::lock_guard   lock(cache_mutex_);
        const std::string key = std::to_string(map) + "|script " + hash16(asset);
        if (refused_maps_[map]) return {};
        if (const auto it = cached_.find(key); it != cached_.end()) return it->second;
        file = script->kind == ScriptKind::Program ? program_file(map, *script, why) : game_script_file(map, *script, why);
        if (!file) {
            const std::string sentence = maps_[map].file_name + " can't be played: " + why + ".";
            notify(to_wide(sentence));
            refuse_level(maps_[map].manifest.level_hash, sentence);
        }
        cached_[key] = file ? to_utf8(*file) : std::string();
    }
    if (!file) say("loader.script.refused " + maps_[map].file_name + " " + hash16(asset) + ": " + why);
    return file ? to_utf8(*file) : std::string();
}

std::optional<std::wstring> MapLoader::game_script_file(std::size_t map, const ScriptInfo& script, std::string& why) {
    std::optional<ScriptGate::GameFile> game = gate_.map_script(script, why);
    if (!game) return std::nullopt;
    say("loader.script.game " + maps_[map].file_name + " " + hash16(script.asset) + " is the game's " + hash16(script.source) +
        (script.level_from.empty() ? "" : " under other level names") + (game->changed ? ", which was changed on this PC" : "") +
        " -> " + to_utf8(game->path));
    return std::move(game->path);
}

std::optional<std::wstring> MapLoader::program_file(std::size_t map, const ScriptInfo& script, std::string& why) {
    const std::string name = "its script " + hash16(script.asset);
    const MemberInfo* member = maps_[map].manifest.member(program_member(script.asset));
    if (member == nullptr || member->size > kLargestProgram) {
        why = name + (member ? " is larger than a script may be" : " is missing");
        return std::nullopt;
    }
    // Read into memory only: what is hashed here is what is checked and run.
    std::vector<std::uint8_t> program(static_cast<std::size_t>(member->size));
    ZipReader                 zip(files_[map].path);
    Sha256                    sha;
    const bool                read = zip.read(member->path, program);
    sha.update(program.data(), program.size());
    if (!read || sha.hex_digest() != script.sha256) {
        why = name + " is damaged";
        return std::nullopt;
    }
    std::optional<std::wstring> module = MapPrograms::module_path();
    if (!module || module->size() + 1 > kEnginePathChars) {
        why = "the map loader lies in a folder whose path is too long";
        return std::nullopt;
    }
    std::string reason;
    if (!programs_.prepare(map, script.asset, program, reason)) {
        while (reason.ends_with('.')) reason.pop_back();
        why = name + " is refused: " + reason;
        return std::nullopt;
    }
    say("loader.script.program " + maps_[map].file_name + " " + hash16(script.asset) + " checked, " +
        std::to_string(program.size()) + " bytes");
    return module;
}

bool MapLoader::redirect(const char* path, char* out, std::size_t out_cap, PathKind* kind) {
    if (path == nullptr || maps_.empty()) return false;
    const std::optional<EnginePath> asked = parse_engine_path(path);
    if (!asked) return false;
    std::string file;
    if (asked->kind == PathKind::Script) {
        if (const std::optional<Served> owner = script_owner(asked->hash)) file = script_file(owner->map, asked->hash);
    } else if (const std::optional<std::size_t> owner = arbitration_.package_owner(asked->hash)) {
        file = cached_member(*owner, asked->member);
    }
    if (file.empty()) return false;
    if (file.size() + 1 > out_cap) {
        say("loader.redirect.refused " + asked->member + ": cache path is longer than the engine's buffer");
        return false;
    }
    std::memcpy(out, file.c_str(), file.size() + 1);
    if (kind) *kind = asked->kind;
    return true;
}

ScriptAnswer MapLoader::other_script(const char* path) {
    const std::string_view text(path);
    const std::string_view name = text.substr(text.find_last_of("/\\") + 1);   // npos + 1 is 0
    std::uint64_t          asset = 0;
    if (name.size() != 20 || !iequals(to_wide(name.substr(16)), L".dll") || !parse_hash16(name.substr(0, 16), asset)) return ScriptAnswer::NotOurs;
    std::string why;
    if (gate_.other_dll_may_load(to_wide(text), why)) return ScriptAnswer::NotOurs;
    say("loader.script.refused " + std::string(text) + ": " + why);
    return ScriptAnswer::Refused;
}

ScriptAnswer MapLoader::script_to_load(const char* path, char* out, std::size_t out_cap) {
    if (path == nullptr || maps_.empty()) return ScriptAnswer::NotOurs;
    const std::optional<EnginePath> asked = parse_engine_path(path);
    if (!asked || asked->kind != PathKind::Script) return other_script(path);
    const std::optional<Served> owner = script_owner(asked->hash);
    if (!owner) return other_script(path);
    const std::string file = script_file(owner->map, asked->hash);
    if (file.empty() || file.size() + 1 > out_cap) return ScriptAnswer::Refused;
    const bool program = script_row(owner->map, asked->hash)->kind == ScriptKind::Program;
    if (program && !programs_.serve(owner->map, asked->hash)) {
        say("loader.script.refused " + maps_[owner->map].file_name + " " + hash16(asked->hash) + ": the host has no room for it");
        return ScriptAnswer::Refused;
    }
    std::memcpy(out, file.c_str(), file.size() + 1);
    if (owner->override_script) session_->note_script_served(owner->map, asked->hash, program ? std::wstring() : to_wide(file));
    return ScriptAnswer::Load;
}

bool MapLoader::ensure_file_sha(std::size_t map) {
    MapFile& f = files_[map];
    if (!f.sha256.empty()) return true;

    for (const CacheRecord& record : cache_records_) {
        if (record.map != maps_[map].manifest.name || record.stamp != f.stamp()) continue;
        f.sha256 = record.sha256;
        f.cache_folder = cache_root() + L"\\" + record.folder;
        return true;
    }

    HANDLE h = CreateFileW(long_path(f.path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        say("loader.cache.refused " + maps_[map].file_name + ": the map file cannot be opened (Windows error " + std::to_string(error) + ")");
        return false;
    }
    Sha256 sha;
    std::vector<char> buf(1u << 20);
    std::uint64_t total = 0;
    DWORD got = 0;
    while (ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr) && got > 0) {
        sha.update(buf.data(), got);
        total += got;
    }
    CloseHandle(h);
    if (total != f.size) {
        say("loader.cache.refused " + maps_[map].file_name + ": the map file changed while the game runs");
        return false;
    }
    f.sha256 = sha.hex_digest();
    std::string why;
    (void)claim_cache_folder(map, why);   // the first file to unpack asks again, and refuses with the reason
    say("loader.cache.hashed " + maps_[map].file_name + " sha256=" + f.sha256);
    return true;
}

bool MapLoader::own_names_manifest(std::size_t map, const MemberInfo& manifest, std::wstring& path, std::string& why) {
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(manifest.size));
    ZipReader                 zip(files_[map].path);
    if (!zip.read(manifest.path, bytes)) {
        why = "the package manifest could not be read";
        return false;
    }
    if (!give_own_names(bytes, arbitration_.own_names(map), why)) return false;

    // Named by what it holds: another set of installed maps gives other names.
    Sha256 sha;
    sha.update(bytes.data(), bytes.size());
    const std::wstring renamed = path + L"." + to_wide(sha.hex_digest().substr(0, 16));
    if (!game_can_open(renamed, why)) return false;
    if (!file_size_is(renamed, bytes.size()) && !write_whole_file(renamed, bytes.data(), bytes.size(), why) &&
        !file_size_is(renamed, bytes.size())) {
        return false;
    }
    path = renamed;
    return true;
}

std::string MapLoader::cached_member(std::size_t map, const std::string& member, std::string* why_not) {
    std::lock_guard lock(cache_mutex_);
    if (refused_maps_[map]) return std::string();
    const std::string key = std::to_string(map) + "|" + member;
    if (const auto it = cached_.find(key); it != cached_.end()) return it->second;

    const std::string& file_name = maps_[map].file_name;
    auto refuse = [&](const std::string& why) {
        say("loader.cache.refused " + file_name + " " + member + ": " + why);
        if (why_not) *why_not = why;
        cached_[key] = std::string();
        return std::string();
    };

    const MemberInfo* info = maps_[map].manifest.member(member);
    if (info == nullptr) return refuse("not listed in manifest.json");
    if (!ensure_file_sha(map)) return refuse("the map file could not be hashed");

    std::string why;
    if (files_[map].cache_folder.empty() && !claim_cache_folder(map, why)) return refuse(why);

    std::wstring target = files_[map].cache_folder + L"\\";
    for (char c : member) target += c == '/' ? L'\\' : static_cast<wchar_t>(c);
    if (!game_can_open(target, why)) return refuse(why);

    std::string how = "reused";
    // A script is unpacked again at every start, whatever lies there.
    if (member.starts_with(kfclvl::kOverlayScriptsDir) || !file_size_is(target, info->size)) {
        create_parent_dirs(target);
        if (!has_room(files_[map].cache_folder, info->size, why)) return refuse(why);
        const std::wstring temp = long_path(target + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp");
        HANDLE h = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            return refuse("cannot create " + to_utf8(target) + because(error));
        }

        ExtractSink sink{h, info->size, {}};
        bool extracted = false;
        {
            ZipReader reader(files_[map].path);
            if (reader.open()) {
                const int index = mz_zip_reader_locate_file(reader.get(), member.c_str(), nullptr, 0);
                extracted = index >= 0 && mz_zip_reader_extract_to_callback(reader.get(), static_cast<mz_uint>(index),
                                                                             write_extracted, &sink, 0);
            }
        }
        CloseHandle(h);
        const std::string sha = sink.sha.hex_digest();
        if (!extracted || sink.written != info->size || sha != info->sha256) {
            DeleteFileW(temp.c_str());
            if (sink.error != ERROR_SUCCESS) return refuse("cannot write " + to_utf8(target) + because(sink.error));
            return refuse(extracted ? "extracted bytes do not match manifest.json's sha256"
                                    : "extraction from the zip failed");
        }
        if (!MoveFileExW(temp.c_str(), long_path(target).c_str(), MOVEFILE_REPLACE_EXISTING)) {
            const DWORD error = GetLastError();
            DeleteFileW(temp.c_str());
            // Another game process may have placed the same verified file first.
            if (!file_size_is(target, info->size)) return refuse("cannot move the extracted file to " + to_utf8(target) + because(error));
        }
        how = "extracted";
    }

    if (!arbitration_.own_names(map).empty() && member.starts_with(std::string(kfclvl::kOverlayPlatformDir) + "manifests/")) {
        if (!own_names_manifest(map, *info, target, why)) return refuse(why);
        how = "renamed";
    }
    std::string path = to_utf8(target);
    say("loader.cache." + how + " " + file_name + " " + member + " -> " + path);
    cached_[key] = path;
    return path;
}

bool MapLoader::verify_adds(std::size_t map) {
    {
        std::lock_guard lock(cache_mutex_);
        if (refused_maps_[map]) return false;
    }
    const MapManifest& mf = maps_[map].manifest;
    std::vector<std::string> members;
    const std::string dir(kfclvl::kOverlayPlatformDir);
    members.push_back(dir + "manifests/" + hash16(mf.adds->hash));
    for (std::uint32_t i = 0; i < mf.adds->parts; ++i) {
        members.push_back(dir + "packages/" + hash16(mf.adds->hash) + "_" + std::to_string(i));
    }
    const auto refuse = [&](const std::string& what) {
        {
            std::lock_guard lock(cache_mutex_);
            refused_maps_[map] = true;
        }
        say("loader.mount.refused " + maps_[map].file_name + ": " + what + " did not verify; nothing of this map is mounted or served this run");
        return false;
    };
    if (!level_hooks_ && (!arbitration_.own_names(map).empty() || arbitration_.has_live_scripts(mf))) {
        const std::string sentence = maps_[map].file_name + " can't be played beside the other installed maps: something else has changed "
                                                            "the game's code. Leave only this map installed.";
        notify(to_wide(sentence));
        refuse_level(mf.level_hash, sentence);
        return refuse("a name it shares with another map (the level-scoped hooks are off)");
    }
    for (const std::string& member : members) {
        std::string why;
        if (!cached_member(map, member, &why).empty()) continue;
        if (!why.empty()) refuse_level(mf.level_hash, maps_[map].file_name + " can't be played: " + why + ".");
        return refuse(member);
    }
    // Override scripts too: a map that cannot serve all of its bytes serves none of them.
    for (const ScriptInfo& s : mf.scripts) {
        if (script_file(map, s.asset).empty()) return refuse("script " + hash16(s.asset));
    }
    return true;
}

void MapLoader::adds_failed(std::size_t map) {
    if (session_) session_->on_adds_merged(map, false);
    const InstalledMap& m = maps_[map];
    if (stock_level(m.manifest.level_hash)) {
        notify(to_wide(m.file_name + " replaces the level " + level_label(m) +
                       ", but its files did not load, so the stock level is played. Install the map again or "
                       "export it again."));
    } else {
        refuse_level(m.manifest.level_hash, m.file_name + " can't be played: its files did not load. Install the map again or export it again.");
    }
}

// A process-scoped replacement is live until the game closes once it is mounted, so its first answer stands.
bool MapLoader::host_allows(std::size_t map) {
    const StockLevel* stock = stock_level(maps_[map].manifest.level_hash);
    if (!options_.allow || stock == nullptr) return true;
    const bool answer_stands = stock->scope == Scope::Process;
    if (answer_stands && mount_tried_[map]) return true;
    const bool allowed = options_.allow(stock->hash);
    session_->set_withheld(map, !allowed);
    if (!allowed) {
        if (answer_stands) mount_tried_[map] = true;
        say("loader.map.withheld " + maps_[map].file_name + ": the host says no, so the stock " + std::string(stock->name) +
            " loads");
    }
    return allowed;
}

std::vector<MountStep> MapLoader::on_level_load(std::uint64_t level_hash, bool engine_ready) {
    std::lock_guard lock(level_mutex_);
    std::vector<MountStep> steps;
    const long fire = ++fires_;
    const std::optional<std::size_t> level_map = find_map_by_level(level_hash);
    say("loader.levelload fire=" + std::to_string(fire) + " level=0x" + hash16(level_hash) +
        (level_hash == kGlobalRootLevel ? " (r14_glb_global_root)"
         : level_map                    ? " (map " + maps_[*level_map].file_name + ")"
                                        : std::string()));
    const std::vector<std::size_t>& order = arbitration_.add_order();
    const bool level_withheld = engine_ready && level_map && !host_allows(*level_map);
    if (level_map && !level_withheld) level_map_ = *level_map;
    else if (leaves_map(level_hash)) level_map_ = kNoMap;
    const auto due = [&](std::size_t m) {
        return !mount_tried_[m] && mounts_at(m, level_hash) && !(level_withheld && m == level_map);
    };
    if (std::none_of(order.begin(), order.end(), due)) return steps;

    if (!engine_ready) {
        say("loader.mount.deferred the resource manager does not exist yet at this level load");
        return steps;
    }
    // Every part is verified before its package mounts: a package merged with a bad part leaves the
    // engine opening a file that does not exist when the level loads.
    for (std::size_t m : order) {
        if (!due(m) || (m != level_map && !host_allows(m))) continue;
        mount_tried_[m] = true;
        if (verify_adds(m)) {
            steps.push_back({maps_[m].manifest.adds->hash, m});
        } else {
            adds_failed(m);
        }
    }
    return steps;
}

// The levels a map stands on load after its own one and belong to it.
bool MapLoader::leaves_map(std::uint64_t level_hash) const {
    const std::size_t map = level_map_;
    if (map == kNoMap) return false;
    const MapManifest& manifest = maps_[map].manifest;
    if (level_hash == manifest.parent_hash || level_hash == manifest.clone_source_hash) return false;
    return session_->classify({level_hash, Origin::None, nullptr}) != FireClass::Inherit;
}

bool MapLoader::mounts_at(std::size_t map, std::uint64_t level_hash) const {
    return level_hash == maps_[map].manifest.level_hash || (level_hash == kGlobalRootLevel && mounts_at_root_[map]);
}

void MapLoader::on_mount_result(const MountStep& step, std::int64_t rc) {
    if (step.map >= maps_.size()) return;
    if (rc == 0) {
        if (session_) session_->on_adds_merged(step.map, true);
    } else {
        adds_failed(step.map);
    }
}

}  // namespace echo::maploader

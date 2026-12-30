#pragma once

// The .kfclvl map file: one file per map, shared by the editor's writer (src/distribution) and the
// EchoMapLoader plugin's reader (loader/). Self-contained on purpose -- the loader builds outside the
// module graph and includes this header by path, so it names nothing but the standard library.
//
// A .kfclvl is a zip (miniz, third_party/miniz):
//
//   manifest.json                                    always the first member
//   thumbnail.png                                    optional
//   overlay/pkg/rad15/win10/manifests/<H_add>        ADDS package: rows whose keys are new;
//   overlay/pkg/rad15/win10/packages/<H_add>_<n>     absent when the map adds nothing
//   overlay/scripts/<asset>.dll                      script DLLs, only in a map with scripts of its own; the loader
//                                                    refuses them (docs/formats/map_scripts.md)
//
// The package is an engine mount pair written by write_engine_mount; the loader mounts the ADDS
// package of every installed map. Format 1 also shipped an OVERRIDES package (id rad_hash(name +
// "/overrides")) mounted for the -level map only; format 2 serves stock-keyed rows by alias instead.
//
// Zip rules (the writer guarantees them, the loader may refuse a file that breaks one):
//   - method STORE (0) or DEFLATE (8) only, chosen per member: DEFLATE unless it does not shrink;
//   - no zip64 (every member and the archive < 4 GiB), no encryption; members carry data
//     descriptors (miniz), so sizes and CRCs are read from the central directory;
//   - DOS time and date fields zero, no comments, no extra fields;
//   - names are ASCII with '/' separators; hashes in names are 16 lowercase hex digits;
//   - member order: manifest.json, thumbnail.png, then every overlay member sorted by name.
//   The same input therefore gives the same bytes (Export and Play write identical files).
//
// manifest.json is UTF-8 JSON; its keys are listed with format2 below.
//   - "rows" are sorted by (type, name) ascending as unsigned; sha256 is over the resource's bytes.
//   - "scripts" are sorted by asset; their rows are written down in docs/formats/map_scripts.md.
//   - "members" lists every member except manifest.json, in archive order; size is uncompressed.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace echo::kfclvl {

inline constexpr std::string_view kExtension = ".kfclvl";

// The loader states its API version as the major FileVersion of its VERSIONINFO resource
// (HIWORD of VS_FIXEDFILEINFO::dwFileVersionMS). Build & Play's preflight reads it there.
inline constexpr std::string_view kLoaderDllName = "EchoMapLoader.dll";   // in nevr's plugins folder (%LOCALAPPDATA%\nevr\echovr\plugins)

inline constexpr std::string_view kManifestMember = "manifest.json";
inline constexpr std::string_view kThumbnailMember = "thumbnail.png";
inline constexpr std::string_view kInfoMember = "info.json";   // optional: {"title", "description", "tags"}
inline constexpr std::string_view kOverlayPlatformDir = "overlay/pkg/rad15/win10/";   // + manifests/, packages/
inline constexpr std::string_view kOverlayScriptsDir = "overlay/scripts/";            // + <asset>.ecsp; in older maps <asset>.dll

inline constexpr std::uint16_t kMethodStore = 0;
inline constexpr std::uint16_t kMethodDeflate = 8;

inline constexpr std::string_view kParentLevelName = "r14_glb_global_mp";
inline constexpr std::uint64_t    kParentLevelHash = 0x3F9915D3001DC28EULL;

// The game's own boot manifests. A map package with either id would replace the stock index.
inline constexpr std::uint64_t kStockManifestMain = 0x48037DC70B0ECAB2ULL;
inline constexpr std::uint64_t kStockManifestAux = 0x2B47AAB238F60515ULL;

// Package ids: H_add = rad_hash(name), H_ovr = rad_hash(name + kOverridesSuffix). The loader reads
// both from manifest.json and never recomputes them.
inline constexpr std::string_view kOverridesSuffix = "/overrides";

// Folders. The loader's root is <nevr root>\echomaps (%LOCALAPPDATA%\nevr\echovr\echomaps, nevr_layout.hpp)
// unless the ECHOMAPS_ROOT environment variable is set (the launch-batch runner and self-tests point each run at
// its own root; players never set it). Maps live in <root>\maps\<name>.kfclvl: Export copies its file there and
// the loader creates the folder empty when it is missing.
//   <root>\cache\<16 digits>\      loader-extracted members, keyed by the .kfclvl's sha256; map.txt there holds all of it.
//                                  Loaders before 1.0.0: <root>\cache\<name>\<sha256>\
//   <root>\EchoMapLoader.log       loader log
inline constexpr std::wstring_view kRootEnvVar = L"ECHOMAPS_ROOT";
inline constexpr std::wstring_view kRootDirName = L"EchoMaps";
inline constexpr std::wstring_view kMapsDirName = L"maps";
inline constexpr std::wstring_view kCacheDirName = L"cache";
inline constexpr std::wstring_view kLoaderLogName = L"EchoMapLoader.log";

// The active map (the only one whose overrides mount) is the map whose own level is loading: the
// map -level names, else the first level-load fire of an installed map's level (A17).

// The loader's log line for a successful mount ends with this.
inline constexpr std::string_view kMountMergedMarker = "-> MERGED";

inline constexpr std::size_t kMaxMapNameLength = 63;

// [a-z][a-z0-9_]*, at most kMaxMapNameLength. Lower case only, because the name is both a file
// name on a case-insensitive file system and the string rad_hash turns into the level id.
// [A-Za-z0-9_.], at most 63: the gametype names a map file may list.
constexpr bool is_valid_gametype(std::string_view gametype) noexcept {
    if (gametype.empty() || gametype.size() > 63) return false;
    for (char c : gametype) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.')) return false;
    }
    return true;
}

constexpr bool is_valid_map_name(std::string_view name) noexcept {
    if (name.empty() || name.size() > kMaxMapNameLength) return false;
    if (name[0] < 'a' || name[0] > 'z') return false;
    for (char c : name) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        if (!ok) return false;
    }
    return true;
}

// The valid map name nearest to what was typed ("My Map 2" -> "my_map_2", "2fort" -> "map_2fort"); a valid
// name comes back unchanged. Empty when nothing usable was typed.
inline std::string to_map_name(std::string_view typed) {
    if (is_valid_map_name(typed)) return std::string(typed);
    std::string out;
    for (char c : typed) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out += c;
        else if (!out.empty() && out.back() != '_') out += '_';
    }
    if (!out.empty() && (out[0] < 'a' || out[0] > 'z')) out.insert(0, "map_");
    if (out.size() > kMaxMapNameLength) out.resize(kMaxMapNameLength);
    while (!out.empty() && out.back() == '_') out.pop_back();
    return out;
}

// The optional manifest "engine_limits" request: engine scratch
// capacities the loader raises at game start, before the engine sizes them. 0 is stock. Only a map
// that needs them carries the key, as the manifest's last key; the loader reads it by name, applies
// the largest request over installed maps, and caps it at these ceilings.
struct EngineLimits {
    std::uint32_t thread_scratch_mb = 0;
    std::uint32_t physics_zone_stack_mb = 0;
    std::uint32_t stack_max_allocs = 0;

    bool any() const noexcept { return thread_scratch_mb != 0 || physics_zone_stack_mb != 0 || stack_max_allocs != 0; }
    bool operator==(const EngineLimits&) const = default;
};
inline constexpr std::string_view kEngineLimitsKey = "engine_limits";

// The optional manifest "submode": the combat sub-mode a map plays under its own name. The game picks
// payload and capture point by level name; while the map is live the loader points that check at it.
// Written only when set, after "thumbnail" and before "engine_limits". A loader that predates the key
// reads such a map as a plain combat map.
inline constexpr std::string_view kSubmodeKey = "submode";
inline constexpr std::string_view kMadeWithKey = "made_with";   // optional, after every known key: loaders name it and go on
// Optional, the last key: the SHA-256 (64 lowercase hex digits) of the <level>.server.json this map was exported with, that of
// the one file for all levels of a map made of several. It is what the map's maker says, never a safety check.
inline constexpr std::string_view kServerFileKey = "server_file_sha256";
inline constexpr std::string_view kSubmodePayload = "payload";
inline constexpr std::string_view kSubmodeCapturePoint = "capture_point";
inline constexpr bool is_submode(std::string_view s) noexcept { return s == kSubmodePayload || s == kSubmodeCapturePoint; }
inline constexpr std::uint32_t    kStockThreadScratchMb = 3;
inline constexpr std::uint32_t    kCeilingThreadScratchMb = 16;
inline constexpr std::uint32_t    kStockPhysicsZoneStackMb = 8;
inline constexpr std::uint32_t    kCeilingPhysicsZoneStackMb = 64;
inline constexpr std::uint32_t    kStockStackMaxAllocs = 0x2000;
inline constexpr std::uint32_t    kCeilingStackMaxAllocs = 0x8000;

// -- Format 2: level-scoped overrides (D2c) ---------
//
// Frozen by packet PS; the current format (`inline namespace`, so `kfclvl::X` and
// `kfclvl::format2::X` name the same thing).
//
// Format 2 has no OVERRIDES package. A changed stock-keyed resource ships as an ADDS row under an
// alias key, and the loader swaps (type, stock name) -> (type, alias) at lookup time while the map is
// live. A stock-keyed row whose bytes equal the stock bytes is not shipped at all.
//
// manifest.json (format 2), every key present in this order except engine_limits:
//   "format": 2, "name", "level_hash", "parent", "parent_hash", "gametypes", "author", "version",
//   "loader_min", "loader_max": both kPlainMapLoaderApi, or both kScriptNamesLoaderApi
//   "replaces_stock": true|false        true iff level_hash is a stock roster level. Only an export
//                                       with the force acknowledgement (UI checkbox,
//                                       --force-replace-stock) writes true; the loader refuses a map
//                                       whose flag disagrees with the roster.
//   "clone_source_hash": "<16 hex>"     the stock level whose content the map was cloned from, or
//                                       16 zeros. The loader adds it to the map's chain, so the
//                                       payload's second load of that level inherits (re-audit N4).
//                                       Non-zero values must be roster hashes.
//   "adds": {"package","parts","rows":[{"type","name","size","sha256"}...]}   never null; rows sorted
//                                       by (type, name) as unsigned
//   "overrides": [{"type","name","alias"}...]      [] when none; sorted by (type, name); every
//                                       (type, alias) is an adds row, every (type, name) is not
//   "config_redirects": [{"key","alias"}...]       [] when none; at most kMaxConfigRedirects; alias
//                                       is the name of an adds row
//   "scripts", "members", "thumbnail"   as format 1
//   "submode": "payload"|"capture_point"   optional, only when set (kSubmodeKey)
//   "engine_limits": {...}              optional, always the last key (EngineLimits); a bad entry is
//                                       a logged note, never a refusal
//   "made_with", "platform", "server_file_sha256"   optional, after every key above (kServerFileKey)
//
// Hashes are 16 lowercase hex digits. An alias is keys::override_alias(map name, stock name), that
// is rad_hash("<map>/override/<16 hex of the stock name>"); the loader reads it and never computes it.
inline namespace format2 {

inline constexpr std::uint32_t kFormatVersion = 2;
inline constexpr std::uint32_t kLoaderApiVersion = 3;
// What a map's "loader_min" and "loader_max" say: a map that names the game's scripts needs a loader that reads such
// rows; every other map stays loadable by the loaders before it.
inline constexpr std::uint32_t kPlainMapLoaderApi = 2;
inline constexpr std::uint32_t kScriptNamesLoaderApi = 3;

inline constexpr std::array<std::string_view, 19> kManifestKeys{
    "format",   "name",       "level_hash",     "parent",         "parent_hash",       "gametypes", "author",
    "version",  "loader_min", "loader_max",     "replaces_stock", "clone_source_hash", "adds",      "overrides",
    "config_redirects", "scripts", "members",   "thumbnail",      "engine_limits"};
inline constexpr std::size_t kRequiredManifestKeys = kManifestKeys.size() - 1;   // all but engine_limits
static_assert(kManifestKeys.front() == "format", "manifest_format() relies on format being the first key");
static_assert(kManifestKeys.back() == kEngineLimitsKey, "engine_limits stays the last, optional key");

struct OverrideEntry {
    std::uint64_t type{};
    std::uint64_t name{};    // the stock key the engine asks for
    std::uint64_t alias{};   // the adds row that answers instead
    bool operator==(const OverrideEntry&) const = default;
};

struct ConfigRedirect {
    std::uint64_t key{};     // a JsonConfig key the engine queries, e.g. mp_arena_rules
    std::uint64_t alias{};   // the map's own registered key, e.g. <map>_arena_rules
    bool operator==(const ConfigRedirect&) const = default;
};

inline constexpr std::size_t      kMaxOverrides = std::size_t{1} << 20;
inline constexpr std::size_t      kMaxConfigRedirects = 4;
inline constexpr std::string_view kOverrideAliasLocalPrefix = "override/";

// A blocked level load ends the game with this exit code (TerminateProcess after the log is flushed).
inline constexpr std::uint32_t kBlockExitCode = 0xEC19u;

// <maps folder>\.testmap\: Build & Play clears it and copies the one map under test there. Under
// -testmap the loader indexes only this folder; otherwise only the maps folder itself (no recursion).
inline constexpr std::wstring_view kTestMapsDirName = L".testmap";

// Texture mip packfiles are looked up by names read out of texture bytes, outside the resource
// manager lock, so they can never be override rows: the loader refuses these types (P0b-F16). The
// two streaming lookups are the only callers outside the lock and ask only for these symbols
// (P0 F2), so every other type, named or not, can be an override row. The writer ships a changed
// packfile under a map-scoped name and repoints the map's textures that stream from it.
inline constexpr std::uint64_t kTypeRawTexturePackfile = 0xAE49FAD43254367AULL;        // RawTexturePackfileWin10
inline constexpr std::uint64_t kTypeRawTexturePackfileCache = 0x0B527700DE1F04C7ULL;   // ..._cache
inline constexpr std::uint64_t kTypeTexture = 0x4A4C32C49300B8A0ULL;                   // cgtextureresourceWin10
inline constexpr std::size_t   kTextureStreamedSlots = 16;   // u64 packfile names at +0, -1 = resident

constexpr bool is_texture_packfile_type(std::uint64_t type) noexcept {
    return type == kTypeRawTexturePackfile || type == kTypeRawTexturePackfileCache;
}

// The Quest map file (QUEST follow-up F2): the same format under overlay/pkg/rad15/android/, named <map>.quest.kfclvl,
// its manifest ending in "platform": "android". A PC loader and the PC maps index never take one.
enum class MapPlatform : std::uint8_t { Win10, Android };
inline constexpr std::string_view kPlatformKey = "platform";
inline constexpr std::string_view kQuestMapSuffix = ".quest.kfclvl";
inline constexpr std::string_view kOverlayAndroidDir = "overlay/pkg/rad15/android/";   // + manifests/, packages/
inline constexpr std::uint64_t kTypeRawTexturePackfileAndroid = 0xB3A48859DEA50B62ULL;        // RawTexturePackfileAndroid
inline constexpr std::uint64_t kTypeRawTexturePackfileCacheAndroid = 0x0D06AAE2A05FEDE5ULL;   // ..._cache (by name; no census row)
inline constexpr std::uint64_t kTypeTextureAndroid = 0xE2EFE7289D5985B8ULL;                   // cgtextureresourceAndroid

constexpr bool is_quest_map_file_name(std::wstring_view file) noexcept {
    if (file.size() < kQuestMapSuffix.size()) return false;
    const std::wstring_view tail = file.substr(file.size() - kQuestMapSuffix.size());
    for (std::size_t i = 0; i < tail.size(); ++i) {
        wchar_t c = tail[i];
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
        if (c != static_cast<wchar_t>(kQuestMapSuffix[i])) return false;
    }
    return true;
}

// The manifest's "platform" value, read without a JSON parser: the writer puts the key after every known key and no
// other key has that name, so the last unescaped "platform" followed by a colon is it. Nothing when absent.
inline std::optional<std::string> manifest_platform(std::string_view json) {
    const std::string quoted = "\"" + std::string(kPlatformKey) + "\"";
    std::optional<std::string> found;
    for (std::size_t at = json.find(quoted); at != std::string_view::npos; at = json.find(quoted, at + 1)) {
        if (at > 0 && json[at - 1] == '\\') continue;
        std::size_t i = at + quoted.size();
        const auto skip_space = [&] {
            while (i < json.size() && (json[i] == ' ' || json[i] == '\t' || json[i] == '\r' || json[i] == '\n')) ++i;
        };
        skip_space();
        if (i >= json.size() || json[i] != ':') continue;
        ++i;
        skip_space();
        if (i >= json.size() || json[i] != '"') continue;
        const std::size_t end = json.find('"', i + 1);
        if (end == std::string_view::npos) continue;
        found = std::string(json.substr(i + 1, end - i - 1));
    }
    return found;
}

// The "format" number of a manifest.json of any format, read without a JSON parser: every format
// writes it as the first key. Nothing when the text does not start that way.
constexpr std::optional<std::uint64_t> manifest_format(std::string_view json) noexcept {
    std::size_t i = 0;
    const auto skip_space = [&] {
        while (i < json.size() && (json[i] == ' ' || json[i] == '\t' || json[i] == '\r' || json[i] == '\n')) ++i;
    };
    const auto eat = [&](std::string_view token) {
        if (json.substr(i, token.size()) != token) return false;
        i += token.size();
        return true;
    };
    skip_space();
    if (!eat("{")) return std::nullopt;
    skip_space();
    if (!eat("\"format\"")) return std::nullopt;
    skip_space();
    if (!eat(":")) return std::nullopt;
    skip_space();
    std::uint64_t value = 0;
    std::size_t   digits = 0;
    for (; i < json.size() && json[i] >= '0' && json[i] <= '9'; ++i, ++digits) {
        if (digits == 9) return std::nullopt;
        value = value * 10 + static_cast<std::uint64_t>(json[i] - '0');
    }
    if (digits == 0 || (digits > 1 && json[i - digits] == '0')) return std::nullopt;
    if (i < json.size() && json[i] != ',' && json[i] != '}' && json[i] != ' ' && json[i] != '\t' &&
        json[i] != '\r' && json[i] != '\n')
        return std::nullopt;
    return value;
}

// The one sentence for a map file whose format is not 2. The loader logs it and shows it as an
// in-game notice; the editor's maps-folder scan shows it too. `file` is the file name.
inline std::string wrong_format_sentence(std::string_view file, std::uint64_t format) {
    std::string out(file);
    if (format < kFormatVersion) {
        out += " was made by an older editor (format " + std::to_string(format) +
               "). Open its project in EchoConstruct and export it again; this game's map loader reads format 2 only.";
    } else {
        out += " was made by a newer editor (format " + std::to_string(format) +
               "). Update EchoMapLoader.dll; this one reads format 2 only.";
    }
    return out;
}

// Two installed files for one level: the file whose name, ASCII-lower-cased, is smaller by UTF-16
// code units wins, and the other is not installed at all. Names differing only in case cannot both
// exist on NTFS; the raw comparison after the folded one keeps the order total regardless.
// loader/test/fixtures/pick_order.tsv is the shared fixture for the loader and the editor's scan.
constexpr bool pick_precedes(std::wstring_view a, std::wstring_view b) noexcept {
    const auto fold = [](wchar_t c) { return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c; };
    const std::size_t n = a.size() < b.size() ? a.size() : b.size();
    for (std::size_t i = 0; i < n; ++i) {
        if (fold(a[i]) != fold(b[i])) return fold(a[i]) < fold(b[i]);
    }
    if (a.size() != b.size()) return a.size() < b.size();
    return a < b;
}

}  // namespace format2

}  // namespace echo::kfclvl

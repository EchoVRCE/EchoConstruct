#include <echo/distribution/play.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
#include <ctime>
#include <system_error>

#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/nevr_layout.hpp>

namespace echo::dist {
namespace {

namespace fs = std::filesystem;

struct Pattern {
    std::string_view marker_id;
    std::string_view text;   // the line contains this
};

// Strings are the engine's own, read in the r14 logs of 2026-08-21 and 2026-09-25 and in echovr.exe's
// string table. "map_loaded" is matched separately: it
// depends on the level hash.
constexpr std::array kMarkers = {
    Marker{"cl_args", MarkerKind::Progress, "Game started."},
    Marker{"loader_attached", MarkerKind::Progress, "The map loader started with the game."},
    Marker{"root_fire", MarkerKind::Progress, "The loader saw the shared root level load."},
    Marker{"mount_merged", MarkerKind::Progress, "Map package mounted by the loader."},
    Marker{"loading_global", MarkerKind::Progress, "Loading the shared multiplayer level."},
    Marker{"session_start", MarkerKind::Progress, "Session starting."},
    Marker{"loading_map", MarkerKind::Progress, "Loading the map."},
    Marker{"map_loaded", MarkerKind::Progress, "Map loaded."},
    Marker{"in_game", MarkerKind::Progress, "In game."},
    Marker{"spawned", MarkerKind::Progress, "Player spawned."},
    Marker{"spawn_id_missing", MarkerKind::Warning,
           "A spawn point ID the gametype asks for is missing; the player used a fallback spawn."},
    Marker{"already_loaded", MarkerKind::Failure,
           "An override arrived after the game had loaded that resource, so it did not apply."},
    Marker{"manifest_missing", MarkerKind::Failure, "The game could not find the map's package; the loader did not serve it."},
    Marker{"block_size", MarkerKind::Failure, "The map package's block size is larger than the game accepts."},
    Marker{"script_dll_failed", MarkerKind::Failure, "A script DLL failed to load."},
    Marker{"script_bindings_missing", MarkerKind::Failure, "A script DLL has no setup_bindings function."},
    Marker{"no_spawnpoints", MarkerKind::Failure, "The map has no spawn points; add at least one Primary spawn."},
    Marker{"server_load_failed", MarkerKind::Failure, "The server failed to load the level."},
    Marker{"level_load_failed", MarkerKind::Failure,
           "The game could not load the map, so it will not get in game."},
    Marker{"missing_actor", MarkerKind::Failure,
           "A component in the map belongs to an object the map does not contain, so the game refuses the level."},
    Marker{"vr_init_failed", MarkerKind::Failure, "The game tried to start in VR; the launch profile is wrong."},
    Marker{"crash", MarkerKind::Failure, "The game crashed."},
    Marker{"mount_deferred", MarkerKind::Warning, "The loader deferred the mount past the shared root level."},
    Marker{"mount_not_merged", MarkerKind::Failure, "The game did not merge the map package."},
    Marker{"loader_refused", MarkerKind::Failure, "The map loader refused a map, a hook or a file."},
    Marker{"plugin_not_loaded", MarkerKind::Failure,
           "nevr did not load the map loader plugin, so no map is served; update it in EchoConstruct under Settings > Game."},
    Marker{"overrides_skipped", MarkerKind::Failure, "The loader skipped the map's overrides."},
    Marker{"udp_bound", MarkerKind::Warning, "The game opened a network socket on all addresses (logged, not stopped)."},
    Marker{"net_peer", MarkerKind::Failure, "The game tried to reach an address outside this PC and was stopped."},
    Marker{"timeout", MarkerKind::Failure, "The game did not get in game in time."},
    Marker{"exited", MarkerKind::Failure, "The game closed before getting in game."},
    Marker{"offline_applied", MarkerKind::Progress, "The game starts offline."},
    Marker{"offline_refused", MarkerKind::Failure, "The game could not start offline, so it was closed. It did not go online."},
    Marker{"public_session", MarkerKind::Failure, "The game was about to open an online match instead of your test, so it was closed."},
    Marker{"not_owned", MarkerKind::Failure,
           "Echo VR couldn't confirm that you own it, so it was closed. Start it once the normal way, then press Play again."},
    Marker{"sign_in_refused", MarkerKind::Warning, "Echo VR couldn't sign in; it tries again."},
};

constexpr std::array kPatterns = {
    Pattern{"cl_args", "CL Args:"},
    Pattern{"loader_attached", "loader.attach EchoMapLoader"},
    Pattern{"plugin_not_loaded", "[NEVR.PLUGIN] EchoMapLoader (EchoMapLoader.dll): "},   // nevr's FailPluginLoad line
    Pattern{"offline_applied", "loader.offline.applied"},
    Pattern{"offline_refused", "loader.offline.refused the game could not start offline, so it is closed"},
    Pattern{"public_session", "creation of a public session"},
    Pattern{"not_owned", "App running from non-trusted source"},
    Pattern{"not_owned", "Failed entitlement check"},
    Pattern{"sign_in_refused", "Log in request failed: Service unavailable"},
    Pattern{"root_fire", "loader.levelload fire=1 level=0x43934C379CF1E366"},
    Pattern{"mount_deferred", "loader.mount.deferred"},
    Pattern{"mount_not_merged", "-> NOT MERGED"},
    Pattern{"loader_refused", "loader.map.refused"},
    Pattern{"loader_refused", "loader.guard.refused"},
    Pattern{"loader_refused", "loader.install.refused"},
    Pattern{"loader_refused", "loader.cache.refused"},
    Pattern{"loader_refused", "loader.redirect.refused"},
    Pattern{"overrides_skipped", "loader.overrides.skipped"},
    Pattern{"mount_merged", kfclvl::kMountMergedMarker},
    Pattern{"loading_global", "to loading global)"},
    Pattern{"session_start", "[NETLOBBY] Starting session"},
    Pattern{"loading_map", "[NETGAME] Loading map"},
    Pattern{"in_game", "NetGame switching state (from ready for game, to in game)"},
    Pattern{"spawn_id_missing", "No spawnpoint with ID"},
    Pattern{"already_loaded", "has already been loaded and cannot apply"},
    Pattern{"manifest_missing", "Failed to find package manifest file"},
    Pattern{"block_size", "larger block size"},
    Pattern{"script_dll_failed", "Failed to load script DLL"},
    Pattern{"script_bindings_missing", "Failed to find script bindings setup"},
    Pattern{"no_spawnpoints", "No spawnpoints found in"},
    Pattern{"server_load_failed", "Dedicated server failed to load level"},
    Pattern{"level_load_failed", "Failed to load level"},
    Pattern{"missing_actor", "Missing actor with nodeid"},
    Pattern{"vr_init_failed", "Failed to initialize Oculus VR session"},
    Pattern{"crash", "Unable to find MiniDumpWriteDump"},
};

bool contains(std::string_view line, std::string_view text) { return line.find(text) != std::string_view::npos; }

}  // namespace

std::span<const Marker> log_markers() { return kMarkers; }

const Marker* find_marker(std::string_view id) {
    for (const Marker& m : kMarkers) {
        if (m.id == id) return &m;
    }
    return nullptr;
}

const Marker* classify_log_line(std::string_view line, u64 level_hash) {
    char loaded[64];
    std::snprintf(loaded, sizeof loaded, "Finished loading level '0x%016llX'", static_cast<unsigned long long>(level_hash));
    if (contains(line, loaded)) return find_marker("map_loaded");
    // "[NETGAME] User <id> (<display name>) spawned"
    if (contains(line, "[NETGAME] User ") && line.ends_with(" spawned")) return find_marker("spawned");
    for (const Pattern& p : kPatterns) {
        if (contains(line, p.text)) return find_marker(p.marker_id);
    }
    return nullptr;
}

std::string loader_refusal(std::string_view line, std::string_view map_file) {
    for (std::string_view what : {"map", "plan", "cache", "script", "mount"}) {
        const std::string start = "loader." + std::string(what) + ".refused " + std::string(map_file);
        const std::size_t at = line.find(start);
        if (at == std::string_view::npos) continue;
        std::string_view rest = line.substr(at + start.size());
        if (contains(rest, "not listed in manifest.json")) return {};   // the game asks for one part more than there are
        const std::size_t colon = rest.find(": ");
        rest.remove_prefix(colon == std::string_view::npos ? std::min<std::size_t>(rest.size(), 1) : colon + 2);
        return std::string(rest);
    }
    return {};
}

bool shareable_log_line(std::string_view line) {
    std::string lower(line);
    for (char& c : lower) c = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    for (std::string_view banned : {"http", "://", "?", "token", "auth", "account", "user", "appdata", "password", "discord", "host:", "host=", "wss", "echovrce"}) {
        if (contains(lower, banned)) return false;
    }
    return true;
}

std::string_view script_trace_kind(std::string_view line) {
    for (std::string_view error : {"Scriptnode", "Failed to load script DLL", "Failed to find script bindings", "Missing actor with nodeid"}) {
        if (contains(line, error)) return "error";
    }
    if (contains(line, "Script:  ") || contains(line, "Target Actor:")) return "context";
    if (contains(line, "loader.script")) return "load";
    return {};
}

void LogTail::skip_existing() {
    std::error_code ec;
    const u64       size = fs::file_size(file_, ec);
    offset_ = ec ? 0 : size;
    partial_.clear();
}

std::vector<std::string> LogTail::poll() {
    std::error_code ec;
    const u64       size = fs::file_size(file_, ec);
    if (ec) return {};
    if (size < offset_) {   // the file was replaced by a new one
        offset_ = 0;
        partial_.clear();
    }
    if (size == offset_) return {};

    Result<std::vector<u8>> bytes = fs_bytes::read_bytes_from(file_, offset_);
    if (!bytes.has_value() || bytes.value().empty()) return {};
    const std::vector<u8>& got = bytes.value();
    std::string chunk(reinterpret_cast<const char*>(got.data()), got.size());
    offset_ += chunk.size();

    partial_ += chunk;
    std::vector<std::string> lines;
    std::size_t              start = 0;
    for (std::size_t nl = partial_.find('\n'); nl != std::string::npos; nl = partial_.find('\n', start)) {
        std::size_t end = nl;
        if (end > start && partial_[end - 1] == '\r') --end;
        lines.emplace_back(partial_, start, end - start);
        start = nl + 1;
    }
    partial_.erase(0, start);
    return lines;
}

namespace {

void skip_space(std::string_view s, std::size_t& i) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
}

void append_utf8(std::string& out, u32 cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

std::optional<u32> hex4(std::string_view s, std::size_t at) {
    if (at + 4 > s.size()) return std::nullopt;
    u32 value = 0;
    for (std::size_t k = at; k < at + 4; ++k) {
        const char c = s[k];
        const int  digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (digit < 0) return std::nullopt;
        value = value * 16 + static_cast<u32>(digit);
    }
    return value;
}

// A JSON string starting at s[i] == '"'; leaves i past the closing quote. `out` may be null to skip.
bool read_json_string(std::string_view s, std::size_t& i, std::string* out) {
    if (i >= s.size() || s[i] != '"') return false;
    for (++i; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '"') {
            ++i;
            return true;
        }
        if (c != '\\') {
            if (out) *out += c;
            continue;
        }
        if (++i >= s.size()) return false;
        switch (s[i]) {
        case 'n': if (out) *out += '\n'; break;
        case 't': if (out) *out += '\t'; break;
        case 'r': if (out) *out += '\r'; break;
        case 'b': if (out) *out += '\b'; break;
        case 'f': if (out) *out += '\f'; break;
        case 'u': {
            std::optional<u32> cp = hex4(s, i + 1);
            if (!cp) return false;
            i += 4;
            if (*cp >= 0xD800 && *cp < 0xDC00 && i + 2 < s.size() && s[i + 1] == '\\' && s[i + 2] == 'u') {
                const std::optional<u32> low = hex4(s, i + 3);
                if (low && *low >= 0xDC00 && *low < 0xE000) {
                    cp = 0x10000 + ((*cp - 0xD800) << 10) + (*low - 0xDC00);
                    i += 6;
                }
            }
            if (out) append_utf8(*out, *cp);
            break;
        }
        default: if (out) *out += s[i]; break;   // \" \\ \/
        }
    }
    return false;
}

// Any JSON value at s[i]: strings honour escapes, objects and arrays nest.
bool skip_json_value(std::string_view s, std::size_t& i) {
    if (i < s.size() && s[i] == '"') return read_json_string(s, i, nullptr);
    int depth = 0;
    while (i < s.size()) {
        const char c = s[i];
        if (c == '"') {
            if (!read_json_string(s, i, nullptr)) return false;
            continue;
        }
        if (c == '{' || c == '[') {
            ++depth;
        } else if (c == '}' || c == ']') {
            if (depth == 0) return true;
            --depth;
        } else if (c == ',' && depth == 0) {
            return true;
        }
        ++i;
    }
    return depth == 0;
}

// The string value of `field` in the JSON object on `line`; nothing when the line is not an object or the
// field is missing or not a string.
std::optional<std::string> json_record_string(std::string_view line, std::string_view field) {
    std::size_t i = 0;
    skip_space(line, i);
    if (i >= line.size() || line[i] != '{') return std::nullopt;
    ++i;
    std::optional<std::string> value;
    while (true) {
        skip_space(line, i);
        std::string key;
        if (!read_json_string(line, i, &key)) return std::nullopt;
        skip_space(line, i);
        if (i >= line.size() || line[i] != ':') return std::nullopt;
        ++i;
        skip_space(line, i);
        if (key == field && i < line.size() && line[i] == '"') {
            value.emplace();
            if (!read_json_string(line, i, &*value)) return std::nullopt;
        } else if (!skip_json_value(line, i)) {
            return std::nullopt;
        }
        skip_space(line, i);
        if (i < line.size() && line[i] == ',') {
            ++i;
            continue;
        }
        if (i < line.size() && line[i] == '}') return value;
        return std::nullopt;
    }
}

}  // namespace

std::optional<std::string> nevr_log_run(std::string_view jsonl_line) { return json_record_string(jsonl_line, "run"); }

std::vector<std::string> nevr_log_messages(std::string_view line) {
    const std::optional<std::string> msg = json_record_string(line, "msg");
    std::vector<std::string> lines;
    if (!msg) return lines;
    std::size_t start = 0;
    while (start <= msg->size()) {
        std::size_t end = msg->find('\n', start);
        if (end == std::string::npos) end = msg->size();
        std::size_t trimmed = end;
        if (trimmed > start && (*msg)[trimmed - 1] == '\r') --trimmed;
        if (trimmed > start) lines.emplace_back(*msg, start, trimmed - start);
        start = end + 1;
    }
    return lines;
}

fs::path nevr_log_dir(const fs::path& loader_root) {
    fs::path root = loader_root.lexically_normal();
    if (!root.has_filename()) root = root.parent_path();
    const fs::path under_nevr_root(nevr_layout::kLoaderRootUnderNevrRoot);
    fs::path nevr_root = root;
    for (auto part = under_nevr_root.begin(); part != under_nevr_root.end(); ++part) nevr_root = nevr_root.parent_path();
    if (nevr_root.empty() || root != (nevr_root / nevr_layout::kLoaderRootUnderNevrRoot).lexically_normal()) return {};
    return nevr_root / nevr_layout::kLogsDir;
}

std::string nevr_run_id(u32 pid, u64 created_filetime) {
    return foundation::key_spelling(foundation::HexKey(pid, foundation::kHexShort)) + "-" +
           foundation::key_spelling(foundation::HexKey(created_filetime, foundation::kHexShort));
}

NevrRunLogs::NevrRunLogs(fs::path log_dir, u32 pid, u64 created_filetime)
    : log_dir_(std::move(log_dir)), pid_(pid), created_filetime_(created_filetime) {
    // nevr names a log by the UTC time it opens it, nevr-YYYY-MM-DDTHH-MM-SS.mmm.jsonl, never before the process
    // started, so names below the start's second belong to older runs.
    constexpr u64     kFiletimeUnixEpoch = 116444736000000000ull;
    const std::time_t secs = created_filetime > kFiletimeUnixEpoch ? static_cast<std::time_t>((created_filetime - kFiletimeUnixEpoch) / 10000000ull) : 0;
    std::tm           utc{};
    if (gmtime_s(&utc, &secs) != 0) return;
    char floor[32];
    std::snprintf(floor, sizeof floor, "nevr-%04d-%02d-%02dT%02d-%02d-%02d", utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                  utc.tm_hour, utc.tm_min, utc.tm_sec);
    name_floor_ = floor;
}

std::vector<std::string> NevrRunLogs::poll() {
    std::vector<std::string> messages;
    const auto take = [&messages](const std::vector<std::string>& raw) {
        for (const std::string& line : raw) {
            for (std::string& m : nevr_log_messages(line)) messages.push_back(std::move(m));
        }
    };
    for (LogTail& tail : runs_) take(tail.poll());

    std::vector<fs::path> fresh;
    std::error_code       ec;
    for (fs::directory_iterator it(log_dir_, ec), end; !ec && it != end; it.increment(ec)) {
        std::string name = echo::path_utf8(it->path().filename());
        if (!name.starts_with("nevr-") || !name.ends_with(".jsonl") || name.size() < 6 || name[5] < '0' || name[5] > '9') continue;
        if (name < name_floor_ || !seen_.insert(std::move(name)).second) continue;
        fresh.push_back(it->path());
    }
    std::sort(fresh.begin(), fresh.end());   // one folder, so path order is name order is start order
    for (fs::path& file : fresh) undecided_.emplace_back(std::move(file));

    // A log is this run's when its first record carries the run's id. The nevr host's own log (opened at the
    // process start, with an id of its own) and other processes' logs are dropped.
    for (auto it = undecided_.begin(); it != undecided_.end();) {
        const std::vector<std::string> raw = it->poll();
        if (raw.empty()) {
            ++it;
            continue;
        }
        if (nevr_log_run(raw.front()) == nevr_run_id(pid_, created_filetime_)) {
            take(raw);
            runs_.push_back(std::move(*it));
        }
        it = undecided_.erase(it);
    }
    return messages;
}

std::optional<fs::path> NevrRunLogs::newest() const {
    if (runs_.empty()) return std::nullopt;
    return runs_.back().file();
}

std::optional<fs::path> find_game_log(const fs::path& log_dir, u32 pid) {
    const std::string       suffix = "_" + std::to_string(pid) + ".log";
    std::optional<fs::path> newest;
    fs::file_time_type      newest_time{};
    std::error_code         ec;
    for (fs::directory_iterator it(log_dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = echo::path_utf8(it->path().filename());
        if (!name.starts_with("[r14(client)]") || !name.ends_with(suffix)) continue;
        std::error_code          time_ec;
        const fs::file_time_type written = it->last_write_time(time_ec);
        if (time_ec) continue;
        if (!newest || written > newest_time) {
            newest = it->path();
            newest_time = written;
        }
    }
    return newest;
}

}  // namespace echo::dist

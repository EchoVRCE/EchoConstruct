#include "batch.hpp"

#include <algorithm>
#include <cctype>
#include <optional>
#include <cstdio>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <thread>
#include <utility>

#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/owned_dir.hpp>
#include <echo/distribution/play.hpp>

#include "../pose_rig/pose_rows.hpp"

namespace echo_play {
namespace {

namespace fs = std::filesystem;
using echo::Diagnostic;
using echo::Result;
using echo::Severity;
using Clock = std::chrono::steady_clock;

Diagnostic refusal(std::string code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, "ECHO_PLAY." + std::move(code), std::move(message), std::move(subject), {}};
}

std::vector<std::string> split(const std::string& text, char separator) {
    std::vector<std::string> parts;
    std::string              part;
    std::istringstream       in(text);
    while (std::getline(in, part, separator)) parts.push_back(part);
    if (!text.empty() && text.back() == separator) parts.emplace_back();
    return parts;
}

bool parse_seconds(const std::string& text, double& out) {
    char* end = nullptr;
    out = std::strtod(text.c_str(), &end);
    return !text.empty() && end == text.c_str() + text.size() && out >= 0;
}

Result<std::vector<Check>> parse_checks(const std::string& cell, const std::string& where) {
    std::vector<Check> checks;
    if (cell == "-") return checks;
    for (const std::string& item : split(cell, ',')) {
        if (item.starts_with("text:") && item.size() > 5) {
            checks.push_back({"", item.substr(5)});
        } else if (echo::dist::find_marker(item) != nullptr) {
            checks.push_back({item, ""});
        } else {
            return std::vector{refusal("UNKNOWN_MARKER", where + ": '" + item + "' is neither a marker id nor text:<substring>")};
        }
    }
    return checks;
}

bool is_capture_size(WindowSize size) {
    const WindowSize wanted = capture_size();
    return size.width == wanted.width && size.height == wanted.height;
}

// The rung's "window size" row. FAIL only for a window seen in game at another size; a rung that
// never reached in_game has its own FAIL rows.
// The rig's frames as it judged them. Probe poses are INVALID by design (the head is pushed), so only a
// frame at the wrong client size, or no frame at all, fails the row: those frames pair with no other.
std::pair<const char*, std::string> rig_frames_row(const fs::path& rig_dir) {
    int             frames = 0, valid = 0, wrong_size = 0;
    std::string     wrong;
    std::error_code ec;
    for (const fs::directory_entry& entry : fs::directory_iterator(rig_dir, ec)) {
        const std::string name = entry.path().filename().string();
        if (!name.ends_with(".readback.tsv")) continue;
        ++frames;
        std::ifstream in(entry.path());
        std::string   line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '') line.pop_back();
            if (line == "verdict	VALID") ++valid;
            if (line == "capture_size	no") {
                ++wrong_size;
                wrong += (wrong.empty() ? " (" : ", ") + name.substr(0, name.size() - 13);
            }
        }
    }
    if (!wrong.empty()) wrong += ")";
    const std::string detail = std::to_string(valid) + " of " + std::to_string(frames) + " frames VALID, " + std::to_string(wrong_size) +
                               " not at 1920x1080" + wrong;
    return {frames == 0 || wrong_size > 0 ? "FAIL" : "INFO", frames == 0 ? "no rig frame in " + rig_dir.string() : detail};
}

std::pair<const char*, std::string> window_size_row(WindowSize last, WindowSize first, int requests) {
    if (last.width == 0) return {"INFO", "no game window seen in game"};
    const bool  ok = is_capture_size(last);
    std::string detail = "client " + size_text(last) + (ok ? ", the capture size" : ", NOT the capture size " + size_text(capture_size()));
    if (requests > 0) detail += "; " + std::to_string(requests) + " resize request(s), the first from " + size_text(first);
    return {ok ? "INFO" : "FAIL", detail};
}

std::string timestamp_ms(std::chrono::milliseconds ms) {
    char text[32];
    std::snprintf(text, sizeof text, "%lld.%03lld", static_cast<long long>(ms.count() / 1000),
                  static_cast<long long>(ms.count() % 1000));
    return text;
}

std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

// The live install that must never be launched by the runner, whatever marker it carries.
bool is_live_install(const fs::path& install_root) {
    std::error_code ec;
    const std::string path = lower(fs::weakly_canonical(install_root, ec).string());
    return path.starts_with("c:\\program files\\") || path.starts_with("c:\\program files (x86)\\");
}

// size, write time and (for files up to 64 MiB) sha256 of every file outside _local, the folder the
// game itself writes. The big package parts are compared by size and write time.
std::map<std::string, std::string> snapshot_install(const fs::path& root) {
    std::map<std::string, std::string> rows;
    std::error_code                    ec;
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path relative = fs::relative(it->path(), root, ec);
        if (relative.begin() != relative.end() && lower(relative.begin()->string()) == "_local") {
            if (it->is_directory()) it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file()) continue;
        std::error_code fec;
        const auto      size = it->file_size(fec);
        const auto      written = it->last_write_time(fec).time_since_epoch().count();
        std::string     row = std::to_string(size) + "\t" + std::to_string(written);
        if (size <= (64u << 20)) {
            echo::Result<std::vector<echo::u8>> bytes = echo::fs_bytes::read_all_bytes(it->path());
            row += "\t" + (bytes.has_value() ? echo::dist::digest_hex(echo::dist::Digest::Sha256, bytes.value()) : "UNREADABLE");
        }
        rows[relative.generic_string()] = row;
    }
    return rows;
}

}  // namespace

bool privacy_denied(std::string_view line) {
    static constexpr std::string_view kTokens[] = {"http", "://", "?", "token", "auth", "account", "user"};
    std::string lower(line);
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return std::any_of(std::begin(kTokens), std::end(kTokens), [&](std::string_view t) { return lower.find(t) != std::string::npos; });
}

std::string sha256_of_file(const fs::path& file) {
    echo::Result<std::vector<echo::u8>> bytes = echo::fs_bytes::read_all_bytes(file);
    return bytes.has_value() ? lower(echo::dist::digest_hex(echo::dist::Digest::Sha256, bytes.value())) : std::string{};
}

std::vector<Diagnostic> check_real_install(const fs::path& install_root, const fs::path& manifest) {
    std::error_code ec;
    std::ifstream   in(manifest, std::ios::binary);
    if (manifest.empty() || !in) {
        return {refusal("REAL_INSTALL_MANIFEST", "--allow-real-install needs the pre-staging sha256 manifest of the install", manifest.string())};
    }
    const std::string       root = lower(fs::weakly_canonical(install_root, ec).string()) + "\\";
    const fs::path          backup_dir = manifest.parent_path() / "backup";
    std::vector<Diagnostic> problems;
    bool                    has_exe = false;
    std::size_t             rows = 0;
    std::string             line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        const std::vector<std::string> cells = split(line, '\t');
        const std::string              hash = cells.empty() ? std::string{} : lower(cells.front());
        if (cells.size() < 2 || hash.size() != 64 || hash.find_first_not_of("0123456789abcdef") != std::string::npos) {
            problems.push_back(refusal("REAL_INSTALL_MANIFEST", "a manifest row is not <sha256>\\t[<size>\\t]<path>", line));
            continue;
        }
        ++rows;
        const fs::path    file = cells.back();
        const std::string where = lower(fs::weakly_canonical(file, ec).string());
        if (!where.starts_with(root)) {
            problems.push_back(refusal("REAL_INSTALL_MANIFEST", "the manifest lists a file outside the install", file.string()));
            continue;
        }
        const std::string relative = where.substr(root.size());
        if (relative == "bin\\win10\\echovr.exe") has_exe = true;
        if (!relative.starts_with("bin\\win10\\plugins\\")) continue;
        if (sha256_of_file(file) == hash) continue;
        if (sha256_of_file(backup_dir / file.filename()) != hash) {
            problems.push_back(refusal("REAL_INSTALL_NO_BACKUP",
                                       "a plugins file differs from the manifest and has no matching backup in " + backup_dir.string(),
                                       file.string()));
        }
    }
    if (rows == 0) {
        problems.push_back(refusal("REAL_INSTALL_MANIFEST", "the manifest has no rows", manifest.string()));
    } else if (!has_exe) {
        problems.push_back(refusal("REAL_INSTALL_MANIFEST", "the manifest does not list bin\\win10\\echovr.exe of this install", manifest.string()));
    }
    return problems;
}

namespace {

void write_snapshot(const fs::path& file, const std::map<std::string, std::string>& rows) {
    std::ofstream out(file, std::ios::binary);
    for (const auto& [path, row] : rows) out << path << '\t' << row << '\n';
}

std::vector<std::string> snapshot_diff(const std::map<std::string, std::string>& before,
                                       const std::map<std::string, std::string>& after) {
    std::vector<std::string> changes;
    for (const auto& [path, row] : before) {
        const auto it = after.find(path);
        if (it == after.end()) changes.push_back("removed " + path);
        else if (it->second != row) changes.push_back("changed " + path);
    }
    for (const auto& [path, row] : after) {
        if (!before.contains(path)) changes.push_back("added " + path);
    }
    return changes;
}

std::optional<echo::u64> lowest_free_bytes(const std::vector<fs::path>& paths) {
    std::optional<echo::u64> lowest;
    for (const fs::path& p : paths) {
        const auto free = echo::dist::free_bytes(p);
        if (!free) return std::nullopt;
        lowest = lowest ? std::min(*lowest, *free) : *free;
    }
    return lowest;
}

struct Summary {
    std::ofstream out;
    int           failures = 0;
    void row(const std::string& rung, const std::string& check, const std::string& result, const std::string& detail) {
        const std::string shown = privacy_denied(detail) ? "(detail withheld by the deny filter)" : detail;
        out << rung << '\t' << check << '\t' << result << '\t' << shown << '\n';
        out.flush();
        if (result == "FAIL" || result == "ABORT") ++failures;
        std::printf("%-6s %-28s %-5s %s\n", rung.c_str(), check.c_str(), result.c_str(), shown.c_str());
    }
};

bool seen(const Check& check, const std::vector<echo::dist::PlayEvent>& events, std::string& where) {
    for (const echo::dist::PlayEvent& e : events) {
        const bool hit = check.marker.empty() ? e.line.find(check.text) != std::string::npos
                                              : e.marker != nullptr && e.marker->id == check.marker;
        if (hit) {
            where = timestamp_ms(e.since_launch) + "s " + std::string(e.source) + ": " + e.line.substr(0, 160);
            return true;
        }
    }
    return false;
}

enum class RungEnd { Held, NetPeer, Timeout, Exited, DiskLow, LoadFailed };

void add_forbid(Rung& rung, std::string_view marker) {
    if (std::none_of(rung.forbid.begin(), rung.forbid.end(), [&](const Check& c) { return c.marker == marker; })) {
        rung.forbid.push_back({std::string(marker), ""});
    }
}

}  // namespace

Result<Batch> read_batch(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return std::vector{refusal("BATCH_READ", "cannot read the batch file", file.string())};

    Batch                 batch{file.stem().string(), {}};
    std::set<std::string> ids;
    std::string           line;
    for (int number = 1; std::getline(in, line); ++number) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        const std::string              where = file.filename().string() + ":" + std::to_string(number);
        const std::vector<std::string> cells = split(line, '\t');
        if (cells.size() < 11 || cells.size() > 14) {
            return std::vector{refusal("BATCH_COLUMNS", where + ": expected 11 to 14 tab-separated columns, found " + std::to_string(cells.size()))};
        }
        if (cells[0] == "rung") continue;   // the header row

        Rung rung;
        rung.id = cells[0];
        rung.level = cells[1];
        rung.gametype = cells[2];
        if (rung.id.empty() || !ids.insert(rung.id).second) {
            return std::vector{refusal("BATCH_RUNG_ID", where + ": rung ids must be present and unique")};
        }
        if (cells[3] != "-") {
            for (const std::string& map : split(cells[3], ',')) {
                const fs::path path = file.parent_path() / map;
                if (!echo::kfclvl::is_valid_map_name(path.stem().string()) || path.extension() != echo::kfclvl::kExtension) {
                    return std::vector{refusal("BATCH_MAP", where + ": '" + map + "' is not <map name>.kfclvl")};
                }
                rung.maps.push_back(path);
            }
        }
        if (cells[4] != "-") {
            return std::vector{refusal("BATCH_ACTIVE", where + ": the active-map column is retired (A17): the loader activates "
                                                               "the map -level names, so write '-'")};
        }
        Result<std::vector<Check>> expect = parse_checks(cells[5], where);
        Result<std::vector<Check>> forbid = parse_checks(cells[6], where);
        if (!expect.has_value()) return std::vector<Diagnostic>(expect.diagnostics().begin(), expect.diagnostics().end());
        if (!forbid.has_value()) return std::vector<Diagnostic>(forbid.diagnostics().begin(), forbid.diagnostics().end());
        rung.expect = expect.value();
        rung.forbid = forbid.value();
        add_forbid(rung, "level_load_failed");
        if (!parse_seconds(cells[7], rung.hold_s) || !parse_seconds(cells[8], rung.timeout_s) || rung.timeout_s == 0) {
            return std::vector{refusal("BATCH_SECONDS", where + ": hold_s and timeout_s are seconds, timeout_s above zero")};
        }
        if (cells[9] != "-") {
            for (const std::string& shot : split(cells[9], ',')) {
                double at = 0;
                if (!parse_seconds(shot, at) || at > rung.hold_s) {
                    return std::vector{refusal("BATCH_SHOTS", where + ": shot times are seconds within hold_s")};
                }
                rung.shots.push_back(at);
            }
        }
        rung.observe = cells[10];
        if (rung.observe.empty() || rung.observe == "-") {
            return std::vector{refusal("BATCH_OBSERVE", where + ": every rung needs its written expected observation")};
        }
        if (cells.size() >= 12 && cells[11] != "-") {
            if (cells[11].empty()) return std::vector{refusal("BATCH_FLAGS", where + ": the flags column is \"-\" or names its switches")};
            const auto is_asset = [](const std::string& s) {
                return s.size() == 16 && std::ranges::all_of(s, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
            };
            for (const std::string& flag : split(cells[11], ',')) {
                if (flag.starts_with("nodes@")) {
                    const std::size_t eq = flag.find('=');
                    const std::string asset = eq == std::string::npos ? std::string{} : flag.substr(6, eq - 6);
                    std::vector<std::string> classes = eq == std::string::npos ? std::vector<std::string>{} : split(flag.substr(eq + 1), '+');
                    if (is_asset(asset) && !classes.empty() && std::ranges::find(classes, std::string{}) == classes.end() &&
                        !rung.dll_nodes.contains(asset)) {
                        rung.dll_nodes[asset] = std::move(classes);
                        continue;
                    }
                    return std::vector{refusal("BATCH_FLAGS", where + ": nodes@<asset>=<Class>+<Class> names one 16-digit lowercase hex script asset, once, and its classes")};
                }
                if (flag.starts_with("nodes=") && rung.script_nodes.empty()) {
                    rung.script_nodes = split(flag.substr(6), '+');
                    if (std::ranges::find(rung.script_nodes, std::string{}) == rung.script_nodes.end()) continue;
                    return std::vector{refusal("BATCH_FLAGS", where + ": nodes= lists node class names joined by +")};
                }
                if (flag.starts_with("carriednodes=") && rung.carried_nodes.empty()) {
                    rung.carried_nodes = split(flag.substr(13), '+');
                    continue;
                }
                if (flag.starts_with("carried=") && rung.carried_scripts.empty()) {
                    rung.carried_scripts = split(flag.substr(8), '+');
                    if (std::ranges::all_of(rung.carried_scripts, is_asset)) continue;
                    return std::vector{refusal("BATCH_FLAGS", where + ": carried= lists 16-digit lowercase hex script assets joined by +")};
                }
                if ((flag == "lobbyteam=1" || flag == "lobbyteam=2") && rung.lobby_team == 0) {
                    rung.lobby_team = flag.back() - '0';
                    continue;
                }
                const echo::u8 bit = echo::dist::offline_extra_from_name(flag);
                if (bit == 0) {
                    return std::vector{refusal("BATCH_FLAGS", where + ": flag '" + flag + "' is not capturevp2, lobbyteam=1, lobbyteam=2, "
                                                                     "nodes=<Class>+<Class>, nodes@<asset>=<Class>+<Class>, carried=<asset>+<asset> or carriednodes=<Class>+<Class>")};
                }
                rung.extras |= bit;
            }
        }
        if (cells.size() >= 13 && cells[12] != "-") {
            if (cells[12] != "on" && cells[12] != "off") {
                return std::vector{refusal("BATCH_TESTMAP", where + ": the testmap column is on, off or -, not '" + cells[12] + "'")};
            }
            rung.testmap = cells[12] == "on";
        }
        if (cells.size() == 14 && cells[13] != "-") {
            std::set<std::string> listed;
            for (const std::string& name : split(cells[13], ',')) {
                const fs::path pose_file(name);
                if (name.empty() || pose_file.filename().string() != name || pose_file.extension() != ".tsv" || !listed.insert(name).second) {
                    return std::vector{refusal("BATCH_POSES", where + ": '" + name + "' is not a pose file name (<name>.tsv in --poses, listed once)")};
                }
                rung.pose_files.push_back(name);
            }
        }
        const bool rig = (rung.extras & echo::dist::kOfflineCaptureVp2) != 0;
        if (rig && rung.pose_files.empty()) {
            return std::vector{refusal("BATCH_POSES", where + ": a capturevp2 rung lists its pose files in the poses column; the level never picks them")};
        }
        if (!rig && !rung.pose_files.empty()) {
            return std::vector{refusal("BATCH_POSES", where + ": only a capturevp2 rung has poses; write '-'")};
        }
        if (rig && !echo::pose_rig::is_pose_set_name(rung.id)) {
            return std::vector{refusal("BATCH_RUNG_ID", where + ": a capturevp2 rung's id names its staged pose file: letters, digits, '_' and '-'")};
        }
        batch.rungs.push_back(std::move(rung));
    }
    if (batch.rungs.empty()) return std::vector{refusal("BATCH_EMPTY", "the batch has no rungs", file.string())};
    return batch;
}

namespace {

std::string mib(echo::u64 bytes) { return std::to_string((bytes + (1u << 20) - 1) >> 20) + " MiB"; }

struct ValidatorVerdict {
    bool        ok = false;
    std::string detail;
};

// The product validator, tools/echo_play/check_kfclvl.py: exit 0 = the map is fit to launch. A failure names its first
// problem, the first indented line under the FAIL header.
ValidatorVerdict check_kfclvl(const fs::path& map) {
    const fs::path    script = fs::path(ECHO_SOURCE_DIR) / "tools" / "echo_play" / "check_kfclvl.py";
    const std::string command = "python \"" + script.string() + "\" \"" + map.string() + "\" 2>&1";
    FILE*             pipe = _popen(command.c_str(), "r");
    if (pipe == nullptr) return {false, "could not run python " + script.string()};
    std::string first_line, first_problem, line;
    char        buf[512];
    while (std::fgets(buf, sizeof buf, pipe) != nullptr) {
        line += buf;
        if (line.back() != '\n') continue;
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
        if (first_line.empty()) first_line = line;
        const std::size_t text = line.find_first_not_of(' ');
        if (first_problem.empty() && text != std::string::npos && text > 0 && line.compare(text, 8, "warning:") != 0) {
            first_problem = line.substr(text);
        }
        line.clear();
    }
    if (first_line.empty()) first_line = line;
    const int rc = _pclose(pipe);
    if (rc == 0) return {true, "check_kfclvl.py: OK"};
    return {false, "check_kfclvl.py rc=" + std::to_string(rc) + ": " +
                       (!first_problem.empty() ? first_problem : !first_line.empty() ? first_line : std::string("no output"))};
}

std::size_t pose_row_count(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    std::size_t   rows = 0;
    std::string   line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty() && line.front() != '#') ++rows;
    }
    return rows;
}

// map name -> sha256 from the MANIFEST.tsv beside the maps; empty when there is none.
std::map<std::string, std::string> read_map_manifest(const fs::path& file) {
    std::map<std::string, std::string> rows;
    std::ifstream                      in(file, std::ios::binary);
    std::string                        line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        const std::vector<std::string> cells = split(line, '\t');
        if (cells.size() >= 2) rows[cells[0]] = lower(cells[1]);
    }
    return rows;
}

// sha256 by lower-cased canonical path; malformed rows are left to check_real_install to report.
std::map<std::string, std::string> manifest_hashes(const fs::path& manifest) {
    std::map<std::string, std::string> hashes;
    std::ifstream                      in(manifest, std::ios::binary);
    std::string                        line;
    while (in && std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        const std::vector<std::string> cells = split(line, '\t');
        if (cells.size() < 2) continue;
        std::error_code ec;
        hashes[lower(fs::weakly_canonical(cells.back(), ec).string())] = lower(cells.front());
    }
    return hashes;
}

bool expects_text(const Rung& rung, std::string_view text) {
    return std::any_of(rung.expect.begin(), rung.expect.end(), [&](const Check& c) { return c.marker.empty() && c.text == text; });
}

// The dry run's launch preconditions, one summary row each. Nothing here writes outside out_dir.
void dry_run_checks(const Batch& batch, const RunOptions& options, bool real_install, Summary& summary) {
    std::error_code ec;
    const fs::path  plugins = options.install_root / "bin" / "win10" / "plugins";
    const fs::path  backup_dir = options.real_install_manifest.parent_path() / "backup";

    if (!real_install) {
        const bool staging = fs::exists(options.install_root / kStagingMarker, ec);
        summary.row("batch", "install", staging ? "OK" : "FAIL",
                    staging ? "staging install (" + std::string(kStagingMarker) + ")" : "no " + std::string(kStagingMarker) + " and not the real install");
    } else if (options.real_install_manifest.empty()) {
        summary.row("batch", "install", "FAIL", "the real install needs --allow-real-install <pre_manifest.tsv> (its folder holds backup\\)");
    } else if (!fs::exists(options.real_install_manifest, ec)) {
        summary.row("batch", "install", "PENDING",
                    "real install; write " + options.real_install_manifest.string() + " (sha256 of plugins\\, bin\\win10 dll/exe) before the run");
    } else {
        const std::vector<Diagnostic> problems = check_real_install(options.install_root, options.real_install_manifest);
        summary.row("batch", "install", problems.empty() ? "OK" : "FAIL",
                    problems.empty() ? "real install, manifest accepted" : problems.front().message + " " + problems.front().subject);
    }

    const echo::dist::PreflightOptions preflight_options{options.exe.empty(), options.require_loader,
                                                         options.exe.empty() ? std::nullopt : std::optional<fs::path>(options.install_root)};
    const echo::Status ready = echo::dist::preflight(options.install_root, preflight_options);
    if (ready.ok()) summary.row("batch", "preflight", "OK", "game version, loader and no running game");
    for (const Diagnostic& d : ready.diagnostics()) {
        const bool staged_later = real_install && (d.code.ends_with("NO_LOADER") || d.code.ends_with("LOADER_VERSION"));
        summary.row("batch", "preflight " + d.code, staged_later ? "PENDING" : "FAIL", d.message + (staged_later ? " (staged at plan step 3)" : ""));
    }

    // Files staging adds (must be new, else backed up first) and the plugins already there (backup targets).
    std::vector<fs::path> pose_sets;
    for (const Rung& rung : batch.rungs) {
        if (rung.extras & echo::dist::kOfflineCaptureVp2) pose_sets.push_back(plugins / "EchoPoseRig" / "poses" / (rung.id + ".tsv"));
    }
    std::vector<fs::path> staged = {plugins / "EchoMapLoader.dll", plugins / "EchoNetFence.dll"};
    if (!pose_sets.empty()) staged.push_back(plugins / "EchoPoseRig.dll");
    staged.insert(staged.end(), pose_sets.begin(), pose_sets.end());
    // A staged name already in the install is the player's file: staging overwrites it, so the restore
    // must copy the backup back (sha256 = its pre_manifest row), never delete what is there.
    const std::map<std::string, std::string> pre_hashes = manifest_hashes(options.real_install_manifest);
    for (const fs::path& file : staged) {
        const std::string name = "stage " + fs::relative(file, plugins, ec).string();
        if (!fs::exists(file, ec)) {
            summary.row("batch", name, "OK", "new file, removed after the run");
            continue;
        }
        const fs::path copy = backup_dir / file.filename();
        const auto     pre = pre_hashes.find(lower(fs::weakly_canonical(file, ec).string()));
        if (pre == pre_hashes.end()) {
            summary.row("batch", name, "PENDING",
                        "already in the install and not in the pre_manifest: add its row, back it up to " + copy.string() +
                            " before staging over it; restore = copy back + sha256 check, never delete");
        } else if (fs::exists(copy, ec) && sha256_of_file(copy) == pre->second) {
            summary.row("batch", name, "OK", "backup matches its pre_manifest row: restore = copy " + copy.string() + " back + sha256 check, never delete");
        } else {
            summary.row("batch", name, "PENDING",
                        "already in the install: back it up to " + copy.string() +
                            " (must match its pre_manifest row) before staging over it; restore = copy back + sha256 check, never delete");
        }
    }
    std::set<std::string> staged_names;
    for (const fs::path& file : staged) staged_names.insert(lower(file.string()));
    for (fs::recursive_directory_iterator it(plugins, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file() || staged_names.contains(lower(it->path().string()))) continue;
        std::error_code   rec;
        const std::string relative = fs::relative(it->path(), plugins, rec).string();
        const fs::path    copy = backup_dir / it->path().filename();
        const bool        backed_up = !options.real_install_manifest.empty() && fs::exists(copy, rec) &&
                               sha256_of_file(copy) == sha256_of_file(it->path());
        summary.row("batch", "backup plugins\\" + relative, backed_up || !real_install ? "OK" : "PENDING",
                    backed_up ? "backup matches: " + copy.string()
                              : real_install ? "copy to " + copy.string() + " (plan step 1)" : "staging install, no backup needed");
    }

    std::map<fs::path, std::map<std::string, std::string>> manifests;
    echo::u64                                              need = 64ull << 20;   // logs and summaries
    for (const Rung& rung : batch.rungs) {
        for (const fs::path& map : rung.maps) {
            const fs::path manifest = map.parent_path() / "MANIFEST.tsv";
            if (!manifests.contains(manifest)) manifests[manifest] = read_map_manifest(manifest);
            const auto&       rows = manifests[manifest];
            const std::string name = map.stem().string();
            if (!fs::exists(map, ec)) {
                summary.row(rung.id, "map " + name, "FAIL", "missing: " + map.string());
                continue;
            }
            const ValidatorVerdict validated = check_kfclvl(map);
            summary.row(rung.id, "check " + name, validated.ok ? "OK" : "FAIL", validated.detail);
            const echo::u64   size = fs::file_size(map, ec);
            const std::string sha = sha256_of_file(map);
            const auto        row = rows.find(name);
            need += size;
            if (row == rows.end()) {
                summary.row(rung.id, "map " + name, "FAIL", "no row in " + manifest.string() + " (sha256 " + sha + ")");
            } else {
                summary.row(rung.id, "map " + name, row->second == sha ? "OK" : "FAIL",
                            (row->second == sha ? "sha256 " : "sha256 differs from MANIFEST: ") + sha + ", " + mib(size));
            }
        }
        if (rung.extras & echo::dist::kOfflineCaptureVp2) {
            std::size_t rows = 0;
            std::string files;
            std::string unusable;
            for (const std::string& name : rung.pose_files) {
                const std::size_t count = options.poses_dir.empty() ? 0 : pose_row_count(options.poses_dir / name);
                if (count == 0) unusable += (unusable.empty() ? "" : ", ") + name;
                rows += count;
                files += (files.empty() ? "" : " + ") + name;
            }
            need += static_cast<echo::u64>(rows) * (6ull << 20);   // one rig BMP per pose
            const bool ok = !options.poses_dir.empty() && unusable.empty();
            summary.row(rung.id, "poses " + rung.id, ok ? "OK" : "FAIL",
                        options.poses_dir.empty() ? "pass --poses <fidelity\\poses>"
                        : ok ? std::to_string(rows) + " poses: " + files + " -> poses\\" + rung.id + ".tsv"
                             : "missing or without pose rows in " + options.poses_dir.string() + ": " + unusable);
        }
        if (expects_text(rung, "rlay.dll is not loaded")) {
            const fs::path rlay = plugins / "rlay.dll";
            const fs::path copy = backup_dir / "rlay.dll";
            const bool     present = fs::exists(rlay, ec);
            const bool     has_copy = present && fs::exists(copy, ec);
            const bool     backed_up = has_copy && sha256_of_file(copy) == sha256_of_file(rlay);
            // No copy yet is the plan's step 1, still to come; a copy that differs is a real fault.
            summary.row(rung.id, "rlay.dll absent", !present || backed_up ? (present ? "PENDING" : "OK") : has_copy ? "FAIL" : "PENDING",
                        !present    ? "not in plugins"
                        : backed_up ? "move it out before this rung; backup " + copy.string() + " matches"
                        : has_copy  ? "present, and " + copy.string() + " does not match it"
                                    : "present; copy it to " + copy.string() + " (plan step 1), then move it out before this rung");
        }
        if (!rung.testmap.value_or(options.require_loader)) {
            const bool rlay = echo::dist::rlay_installed(options.install_root);
            summary.row(rung.id, "rlay.dll present", rlay ? "OK" : "FAIL",
                        rlay ? "testmap off: rlay's -offline profile is available" : "testmap off needs plugins\\rlay.dll (restore it first)");
        }
    }
    const std::vector<fs::path> volumes = {"C:\\", options.install_root, options.out_dir};
    const auto                  free = lowest_free_bytes(volumes);
    const auto                  min_free = static_cast<echo::u64>(options.min_free_gb * 1024 * 1024 * 1024);
    const bool                  fits = free && *free >= need + min_free;
    summary.row("batch", "disk", fits ? "OK" : "FAIL",
                "needs " + mib(need) + " (map copies, rig frames, logs) + the " + std::to_string(static_cast<int>(options.min_free_gb)) +
                    " GiB floor; lowest free " + (free ? mib(*free) : std::string("unreadable")));
}

Batch with_run_options(Batch batch, const RunOptions& options) {
    for (Rung& rung : batch.rungs) {
        if (!options.maps_dir.empty()) {
            for (fs::path& map : rung.maps) map = options.maps_dir / map.filename();
        }
        if (options.block_network) add_forbid(rung, "net_peer");
    }
    return batch;
}

}  // namespace

Result<BatchOutcome> run_batch(const Batch& input, const RunOptions& options) {
    std::error_code ec;
    const Batch batch = with_run_options(input, options);
    const bool real_install = is_live_install(options.install_root);
    if (!options.dry_run) {
        if (real_install && options.real_install_manifest.empty()) {
            return std::vector{refusal("LIVE_INSTALL",
                                       "the runner never launches an install under Program Files without --allow-real-install <manifest>; "
                                       "use a staging copy",
                                       options.install_root.string())};
        }
        if (real_install) {
            std::vector<Diagnostic> problems = check_real_install(options.install_root, options.real_install_manifest);
            if (!problems.empty()) return problems;
        } else if (!fs::exists(options.install_root / kStagingMarker, ec)) {
            return std::vector{refusal("NOT_STAGING", std::string("the install has no ") + kStagingMarker + "; the runner only launches staging copies",
                                       options.install_root.string())};
        }
        for (const Rung& rung : batch.rungs) {
            for (const fs::path& map : rung.maps) {
                if (!fs::exists(map, ec)) return std::vector{refusal("MAP_MISSING", "rung " + rung.id + " needs a map file that does not exist", map.string())};
            }
        }
        for (const Rung& rung : batch.rungs) {
            if (rung.testmap == true && !options.require_loader) {
                return std::vector{refusal("TESTMAP_NO_LOADER", "rung " + rung.id + " asks for -testmap, which only EchoMapLoader registers, in a --no-loader run")};
            }
            if (!rung.testmap.value_or(options.require_loader) && !echo::dist::rlay_installed(options.install_root)) {
                return std::vector{refusal("NO_RLAY", "rung " + rung.id + " runs without -testmap, on rlay's -offline profile, and plugins\\rlay.dll is missing",
                                           (options.install_root / "bin" / "win10" / "plugins" / "rlay.dll").string())};
            }
        }
    }
    // A non-empty `exe` IS the runner's own dummy-game dry run (batch.hpp), so it is also the
    // signal to scope the GAME_RUNNING check to this run's own install: two agents each running
    // their own dummy game must not refuse each other, while a real batch (empty exe) keeps the
    // product's global check.
    const echo::dist::PreflightOptions preflight_options{
        options.exe.empty(), options.require_loader,
        options.exe.empty() ? std::nullopt : std::optional<fs::path>(options.install_root)};
    if (echo::Status ready = echo::dist::preflight(options.install_root, preflight_options); !options.dry_run && !ready.ok()) {
        return std::vector<Diagnostic>(ready.diagnostics().begin(), ready.diagnostics().end());
    }

    fs::create_directories(options.out_dir, ec);
    const std::vector<fs::path> watched_volumes = {"C:\\", options.install_root, options.out_dir};
    const auto                  min_free = static_cast<echo::u64>(options.min_free_gb * 1024 * 1024 * 1024);

    Summary summary;
    summary.out.open(options.out_dir / "summary.tsv", std::ios::binary);
    summary.out << "rung\tcheck\tresult\tdetail\n";
    if (options.dry_run) dry_run_checks(batch, options, real_install, summary);

    const auto before = snapshot_install(options.install_root);
    write_snapshot(options.out_dir / "install_before.tsv", before);

    BatchOutcome outcome;
    for (std::size_t index = 0; index < batch.rungs.size(); ++index) {
        const Rung&     rung = batch.rungs[index];
        const fs::path  rung_dir = options.out_dir / rung.id;
        // The rung folder sits under the caller's --out: one of the same name echo_play did not make is refused, never emptied.
        echo::Status prepared = echo::dist::remove_owned_dir(rung_dir);
        if (prepared.ok()) prepared = echo::dist::make_owned_dir(rung_dir);
        if (!prepared.ok()) {
            summary.row(rung.id, "setup", "FAIL", prepared.diagnostics().front().message);
            continue;
        }
        std::error_code setup;
        const fs::path maps_root = setup ? fs::path{} : fs::absolute(rung_dir / "EchoMaps", setup);
        if (!setup) fs::create_directories(maps_root / "maps", setup);
        if (setup) {
            summary.row(rung.id, "setup", "FAIL", "the rung folder " + rung_dir.string() + " could not be prepared: " + setup.message());
            continue;
        }

        const auto free = lowest_free_bytes(watched_volumes);
        if (!free || *free < min_free) {
            summary.row(rung.id, "disk", "ABORT", free ? "free space " + std::to_string(*free >> 30) + " GiB is below the limit" : "free space unreadable");
            outcome.stop = BatchStop::DiskLow;
            outcome.stopped_at = rung.id;
            break;
        }
        bool           installed = true;
        const bool     testmap = rung.testmap.value_or(options.require_loader);
        const fs::path maps = echo::dist::maps_folder(options.install_root, maps_root);
        if (testmap && !rung.maps.empty()) {
            // Under -testmap the loader indexes only maps\.testmap\ (D11), so the level map and every
            // sub-level it streams are staged there together, as Build & Play stages a level family.
            Result<fs::path> copy = echo::dist::install_test_map_files(rung.maps, maps);
            if (!copy.has_value()) {
                summary.row(rung.id, "install maps\\.testmap", "FAIL", copy.diagnostics().front().message);
                installed = false;
            }
        } else {
            for (const fs::path& map : rung.maps) {
                Result<fs::path> copy = echo::dist::install_map_file(map, maps);
                if (!copy.has_value()) {
                    summary.row(rung.id, "install " + map.filename().string(), "FAIL", copy.diagnostics().front().message);
                    installed = false;
                }
            }
        }
        if (!installed) continue;

        echo::dist::LaunchRequest request{options.install_root, rung.level, rung.gametype, maps_root, options.exe, rung.extras};
        request.testmap = testmap;
        request.kill_on_close = true;   // a killed runner must not leave the game running
        request.lobby_team = rung.lobby_team;
        if (rung.extras & echo::dist::kOfflineCaptureVp2) request.pose_set = rung.id;
        {
            std::wofstream launch(rung_dir / "launch.txt");
            launch << L"cwd: " << (options.install_root / "bin" / "win10").wstring() << L"\n"
                   << L"args: " << echo::dist::launch_arguments(request) << L"\n";
            for (const auto& [name, value] : echo::dist::launch_environment(request)) launch << name << L"=" << value << L"\n";
        }
        bool                  scripts_bind = true;
        std::set<std::string> carried_seen;
        for (const fs::path& map : rung.maps) {
            for (const ScriptGateRow& gate : host_load_map_scripts(map, rung.script_nodes, rung.carried_scripts, rung_dir / "scripts", rung.carried_nodes, rung.dll_nodes)) {
                summary.row(rung.id, "host-load " + gate.dll, gate.passed ? "OK" : "FAIL", gate.detail);
                scripts_bind = scripts_bind && gate.passed;
                carried_seen.insert(fs::path(gate.dll).stem().string());
            }
        }
        for (const std::string& asset : rung.carried_scripts) {
            if (carried_seen.contains(asset)) continue;
            summary.row(rung.id, "carried " + asset, "FAIL", "carried= names a script DLL none of the rung's maps carry");
            scripts_bind = false;
        }
        if (!scripts_bind) continue;
        if (options.dry_run) {
            summary.row(rung.id, "launch", "DRY", "every offline step passed; launch line in launch.txt");
            continue;
        }
        if (echo::Status ready = echo::dist::preflight(options.install_root, preflight_options); !ready.ok()) {
            summary.row(rung.id, "preflight", "FAIL", ready.diagnostics().front().message);
            continue;
        }

        Result<echo::dist::GameProcess> game = echo::dist::launch_game(request);
        if (!game.has_value()) {
            summary.row(rung.id, "launch", "FAIL", game.diagnostics().front().message);
            continue;
        }
        echo::dist::PlayWatch watch(std::move(game.value()), options.install_root, rung.level, maps_root,
                                        options.block_network ? echo::dist::NetworkGuard::On : echo::dist::NetworkGuard::Off,
                                        options.socket_reader);
        std::ofstream         game_log(rung_dir / "game.log", std::ios::binary);
        std::ofstream         loader_log(rung_dir / "loader.log", std::ios::binary);
        std::ofstream         events_file(rung_dir / "events.tsv", std::ios::binary);
        std::vector<echo::dist::PlayEvent> events;
        std::optional<Clock::time_point>   in_game_at;
        bool                               load_failed = false;
        std::size_t                        next_shot = 0;
        WindowSize                         window_seen, window_first;
        int                                resize_requests = 0;
        auto                               last_disk_check = Clock::now();
        RungEnd                            end = RungEnd::Held;

        const auto take = [&](std::vector<echo::dist::PlayEvent> fresh) {
            for (echo::dist::PlayEvent& e : fresh) {
                // Flushed per line: a runner killed mid-rung keeps every line it was handed.
                const bool denied = privacy_denied(e.line);
                if (!denied) (e.source == "loader" ? loader_log : game_log) << e.line << '\n' << std::flush;
                if (e.marker != nullptr) {
                    events_file << timestamp_ms(e.since_launch) << '\t' << e.source << '\t' << e.marker->id << '\t'
                                << (denied ? "(line withheld by the deny filter)" : e.line) << '\n'
                                << std::flush;
                    if (e.marker->id == "in_game" && !in_game_at) in_game_at = Clock::now();
                    if (e.marker->id == "level_load_failed") load_failed = true;
                }
                events.push_back(std::move(e));
            }
        };
        const auto synthetic = [&](std::string_view id, std::string detail) {
            const auto since = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - watch.process().started());
            take({{since, "guard", echo::dist::find_marker(id), std::move(detail)}});
        };

        for (;;) {
            take(watch.poll());
            if (watch.killed_for_network()) {
                end = RungEnd::NetPeer;
                break;
            }
            // The game stays in "load failed" for good, so waiting for in_game only burns the guard.
            if (load_failed) {
                watch.process().kill();
                end = RungEnd::LoadFailed;
                break;
            }
            if (!watch.process().running()) {
                if (watch.killed_for_network()) {
                    end = RungEnd::NetPeer;
                    break;
                }
                end = RungEnd::Exited;
                synthetic("exited", "exit code " + std::to_string(watch.process().exit_code().value_or(0)));
                break;
            }
            const auto now = Clock::now();
            if (now - last_disk_check > std::chrono::seconds(1)) {
                last_disk_check = now;
                const auto free_now = lowest_free_bytes(watched_volumes);
                if (!free_now || *free_now < min_free) {
                    watch.process().kill();
                    end = RungEnd::DiskLow;
                    break;
                }
            }
            if (!in_game_at) {
                if (now - watch.process().started() > std::chrono::duration<double>(rung.timeout_s)) {
                    watch.process().kill();
                    end = RungEnd::Timeout;
                    synthetic("timeout", "no in_game within " + std::to_string(rung.timeout_s) + " s");
                    break;
                }
            } else {
                bool             requested = false;
                const WindowSize seen = hold_capture_size(watch.process().pid(), requested);
                if (seen.width > 0) window_seen = seen;
                if (requested && resize_requests++ == 0) window_first = seen;
                const double held = std::chrono::duration<double>(now - *in_game_at).count();
                while (next_shot < rung.shots.size() && held >= rung.shots[next_shot]) {
                    char       name[32];
                    WindowSize captured;
                    std::snprintf(name, sizeof name, "shot_%05.1fs.bmp", rung.shots[next_shot]);
                    const bool shot = capture_window(watch.process().pid(), rung_dir / name, captured);
                    summary.row(rung.id, std::string("shot ") + name, shot ? "INFO" : "FAIL",
                                shot ? "captured " + size_text(captured) : std::string("no game window to capture"));
                    ++next_shot;
                }
                if (held >= rung.hold_s) {
                    watch.process().kill();
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        watch.finish();       // the whole tree is gone and the guard has made its last scan
        take(watch.poll());   // what the logs and the guard got before the process went
        if (watch.killed_for_network()) end = RungEnd::NetPeer;

        if (end == RungEnd::DiskLow) {
            summary.row(rung.id, "disk", "ABORT", "free space fell below the limit during the run; the game was closed");
            outcome.stop = BatchStop::DiskLow;
            outcome.stopped_at = rung.id;
            break;
        }
        if (end == RungEnd::LoadFailed) {
            summary.row(rung.id, "level load", "FAIL", "the game logged 'Failed to load level'; the rung ended at once (see game.log)");
        }
        if (end == RungEnd::NetPeer) {
            summary.row(rung.id, "network", "ABORT", "network contact: the game was killed and the batch stops here");
        }
        for (const echo::dist::PlayEvent& e : events) {
            if (e.marker != nullptr && e.marker->id == "udp_bound") summary.row(rung.id, "udp bind", "INFO", e.line);
        }
        const auto [window_status, window_detail] = window_size_row(window_seen, window_first, resize_requests);
        summary.row(rung.id, "window size", window_status, window_detail);
        if (rung.extras & echo::dist::kOfflineCaptureVp2) {
            const auto [rig_status, rig_detail] = rig_frames_row(rung_dir / "pose_rig");
            summary.row(rung.id, "rig frames", rig_status, rig_detail);
        }
        for (const Check& check : rung.expect) {
            std::string where;
            const bool  hit = seen(check, events, where);
            summary.row(rung.id, "expect " + check.label(), hit ? "PASS" : "FAIL", hit ? where : "not seen");
        }
        for (const Check& check : rung.forbid) {
            std::string where;
            const bool  hit = seen(check, events, where);
            summary.row(rung.id, "forbid " + check.label(), hit ? "FAIL" : "PASS", hit ? where : "not seen");
        }
        if (auto log = watch.game_log()) summary.row(rung.id, "game log", "INFO", log->string());

        if (end == RungEnd::NetPeer) {
            outcome.stop = BatchStop::NetworkContact;
            outcome.stopped_at = rung.id;
            std::string skipped;
            for (std::size_t later = index + 1; later < batch.rungs.size(); ++later) skipped += (skipped.empty() ? "" : ",") + batch.rungs[later].id;
            summary.row("batch", "network", "ABORT",
                        "rung " + rung.id + " made network contact; rungs not launched: " + (skipped.empty() ? std::string("none") : skipped));
            break;
        }
    }

    const auto after = snapshot_install(options.install_root);
    write_snapshot(options.out_dir / "install_after.tsv", after);
    const std::vector<std::string> changes = snapshot_diff(before, after);
    summary.row("batch", "install unchanged", changes.empty() ? "PASS" : "FAIL",
                changes.empty() ? std::to_string(before.size()) + " files outside _local identical" : changes.front() + " (+" + std::to_string(changes.size() - 1) + " more)");
    outcome.failures = summary.failures;
    return outcome;
}

}  // namespace echo_play

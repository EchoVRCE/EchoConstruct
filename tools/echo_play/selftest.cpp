#include "batch.hpp"
#include "../../tests/stock_fixture.hpp"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cctype>
#include <fstream>
#include <map>
#include <sstream>
#include <thread>

#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/play.hpp>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <tlhelp32.h>
#include "../../tests/scratch_guard.hpp"
#pragma comment(lib, "ws2_32.lib")

namespace echo_play {
namespace {

namespace fs = std::filesystem;
using echo::u16;
using echo::u32;
using echo::u64;
using echo::u8;

int g_failed = 0;

bool has_code(std::span<const echo::Diagnostic> diags, std::string_view code, std::string_view says = {}) {
    return std::any_of(diags.begin(), diags.end(), [&](const echo::Diagnostic& d) {
        return d.code == code && d.message.find(says) != std::string::npos;
    });
}

std::string codes_of(std::span<const echo::Diagnostic> diags) {
    std::string codes;
    for (const echo::Diagnostic& d : diags) codes += (codes.empty() ? "" : ", ") + d.code;
    return codes.empty() ? "no diagnostic" : codes;
}

void check(bool ok, const std::string& what) {
    std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what.c_str());
    if (!ok) ++g_failed;
}

void section(const char* title) { std::printf("\n== %s ==\n", title); }

std::vector<u8> pseudo_random(std::size_t size, u32 seed) {
    std::vector<u8> bytes(size);
    for (u8& b : bytes) {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        b = static_cast<u8>(seed);
    }
    return bytes;
}

u16 le16(const u8* p) { return static_cast<u16>(p[0] | p[1] << 8); }
u32 le32(const u8* p) { return static_cast<u32>(p[0] | p[1] << 8 | p[2] << 16 | static_cast<u32>(p[3]) << 24); }

struct ZipEntry {
    std::string name;
    u16         method{};
    u16         flags{};
    u16         time{}, date{};
    u16         extra{}, comment{};
};

// Reads the central directory by hand, independently of miniz.
std::vector<ZipEntry> central_directory(const std::vector<u8>& zip) {
    std::vector<ZipEntry> entries;
    if (zip.size() < 22) return entries;
    std::size_t eocd = zip.size() - 22;
    while (eocd > 0 && le32(&zip[eocd]) != 0x06054b50) --eocd;
    std::size_t at = le32(&zip[eocd + 16]);
    const u16   count = le16(&zip[eocd + 10]);
    for (u16 i = 0; i < count && at + 46 <= zip.size() && le32(&zip[at]) == 0x02014b50; ++i) {
        ZipEntry e;
        e.flags = le16(&zip[at + 8]);
        e.method = le16(&zip[at + 10]);
        e.time = le16(&zip[at + 12]);
        e.date = le16(&zip[at + 14]);
        const u16 name_len = le16(&zip[at + 28]);
        e.extra = le16(&zip[at + 30]);
        e.comment = le16(&zip[at + 32]);
        e.name.assign(reinterpret_cast<const char*>(&zip[at + 46]), name_len);
        entries.push_back(e);
        at += 46 + name_len + e.extra + e.comment;
    }
    return entries;
}

std::string hex16(u64 v) {
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(v));
    return text;
}

void write_text(const fs::path& file, const std::string& text) {
    std::ofstream out(file, std::ios::binary);
    out << text;
}

std::map<std::string, std::vector<std::string>> read_summary(const fs::path& file) {
    std::map<std::string, std::vector<std::string>> rows;   // "<rung> <check>" -> result, detail
    std::ifstream                                   in(file, std::ios::binary);
    std::string                                     line;
    while (std::getline(in, line)) {
        std::vector<std::string> cells;
        std::string              cell;
        std::istringstream       split(line);
        while (std::getline(split, cell, '\t')) cells.push_back(cell);
        if (cells.size() >= 3) rows[cells[0] + " " + cells[1]] = {cells[2], cells.size() > 3 ? cells[3] : ""};
    }
    return rows;
}

std::string result_of(const std::map<std::string, std::vector<std::string>>& rows, const std::string& key) {
    const auto it = rows.find(key);
    return it == rows.end() ? "missing" : it->second[0];
}

// ── 1. the .kfclvl writer ──────────────────────────────────────────────────────────────────────
void test_writer(const fs::path& scratch) {
    section("1. .kfclvl writer: determinism, layout, refusals");
    const std::vector<u8> pattern = [] {
        std::vector<u8> bytes(200 * 1024);
        for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<u8>(i % 97);
        return bytes;
    }();
    const std::vector<u8> noise = pseudo_random(64 * 1024, 7);
    std::vector<u8>       dll = pseudo_random(1000, 11);
    dll[0] = 'M';
    dll[1] = 'Z';
    std::vector<u8> png = pseudo_random(300, 13);
    std::memcpy(png.data(), "\x89PNG\r\n\x1a\n", 8);

    const u64         kLightMapType = static_cast<u64>(echo::rad_hash("CGLightMapResourceWin10"));
    const std::string name = "emk2_selftest";
    const u64         level = static_cast<u64>(echo::rad_hash(name));
    echo::dist::MapFile map;
    map.name = name;
    map.gametypes = {"Social_2.0", "echo_arena"};
    map.author = "self \"test\"";
    map.resources = {{0x1111, level, pattern},
                     {0x0999, level, noise},
                     {kLightMapType, 0x576ED3F8428EBC4BULL, std::span(pattern).first(1000)}};
    map.scripts = {{0xABCDEF, dll, echo::dist::RowRole::Add}};
    map.thumbnail_png = png;

    fs::create_directories(scratch / "a");
    fs::create_directories(scratch / "b");
    const fs::path first = scratch / "a" / (name + ".kfclvl");
    const fs::path second = scratch / "b" / (name + ".kfclvl");
    // The stand-in install ships (lightmap, mpl_arena_a) with other bytes, so the map's row is a changed stock row.
    static const std::vector<u8> stock_bytes(1000, 0x33);
    const echo::dist::MountArtifact stock_row{kLightMapType, 0x576ED3F8428EBC4BULL, stock_bytes};
    const echo::Result<echo::dist::StockIndex> loaded = echo::testing::fixture_stock_index(scratch / "stock_fixture", std::span(&stock_row, 1));
    check(loaded.has_value(), "the stand-in stock index loads");
    if (!loaded.has_value()) return;
    const echo::dist::StockIndex& stock = loaded.value();
    const echo::Status wrote_a = echo::dist::write_map_file(map, stock, first);
    const echo::Status wrote_b = echo::dist::write_map_file(map, stock, second);
    check(wrote_a.ok() && wrote_b.ok(), "write_map_file wrote twice into two different folders");
    const auto a = echo::fs_bytes::read_all_bytes(first);
    const auto b = echo::fs_bytes::read_all_bytes(second);
    check(a.has_value() && b.has_value() && a.value() == b.value(), "the two files are byte-identical");
    if (!a.has_value()) return;
    std::printf("  file %s bytes=%zu sha256=%s\n", first.string().c_str(), a.value().size(),
                echo::dist::digest_hex(echo::dist::Digest::Sha256, a.value()).c_str());
    check(!fs::exists(scratch / "a" / ("kfclvl_stage_" + name)), "the staging folder was removed");

    const std::vector<ZipEntry> entries = central_directory(a.value());
    const std::string           add_id = hex16(level);
    std::vector<std::string> expected = {
        "overlay/pkg/rad15/win10/manifests/" + add_id,
        "overlay/pkg/rad15/win10/packages/" + add_id + "_0",
        "overlay/scripts/0000000000abcdef.dll",
    };
    std::sort(expected.begin(), expected.end());
    expected.insert(expected.begin(), {"manifest.json", "thumbnail.png"});
    std::vector<std::string> names;
    bool                     clean = true, has_store = false, has_deflate = false;
    for (const ZipEntry& e : entries) {
        names.push_back(e.name);
        clean = clean && e.extra == 0 && e.comment == 0 && e.time == 0 && e.date == 0 && (e.flags & ~0x8) == 0;
        has_store = has_store || e.method == 0;
        has_deflate = has_deflate || e.method == 8;
        if (e.method != 0 && e.method != 8) clean = false;
    }
    check(names == expected, "members in format order (manifest, thumbnail, sorted overlay)");
    check(clean, "no extra fields, comments, timestamps, UTF-8 or encryption flags; methods 0/8 only");
    check(has_store && has_deflate, "the per-member probe chose DEFLATE for some members and STORE for others");

    const auto refused = [&](echo::dist::MapFile bad, const std::string& code, const std::string& what) {
        const echo::Status s = echo::dist::write_map_file(bad, stock, scratch / "a" / "refused.kfclvl");
        bool                found = false;
        for (const echo::Diagnostic& d : s.diagnostics()) found = found || d.code == code;
        check(!s.ok() && found && !fs::exists(scratch / "a" / "refused.kfclvl"), "refuses " + what + " (" + code + ")");
    };
    echo::dist::MapFile bad = map;
    bad.name = "Emk2_Upper";
    refused(bad, "KFCLVL.NAME", "an upper-case map name");
    bad = map;
    bad.resources.push_back(bad.resources[0]);
    refused(bad, "KFCLVL.DUPLICATE_KEY", "a duplicated resource key");
    bad = map;
    bad.gametypes.clear();
    refused(bad, "KFCLVL.GAMETYPE", "a map without a gametype");
    bad = map;
    bad.scripts[0].dll = std::span(noise).first(10);
    refused(bad, "KFCLVL.SCRIPT_NOT_DLL", "a script that is not a PE file");

    echo::dist::MapFile override_only = map;
    override_only.resources = {map.resources[2]};
    override_only.scripts.clear();
    override_only.thumbnail_png = {};
    const echo::Status ovr = echo::dist::write_map_file(override_only, stock, scratch / "a" / "emk2_ovr_only.kfclvl");
    check(ovr.ok() && central_directory(echo::fs_bytes::read_all_bytes(scratch / "a" / "emk2_ovr_only.kfclvl").value()).size() == 3,
          "an override-only map ships its alias row in the one ADDS package (manifest.json, one manifest, one part; format 2 checked by check_kfclvl.py)");
}

// ── 2. log markers on a real log ───────────────────────────────────────────────────────────────
void test_markers(const fs::path& fixture) {
    section("2. marker table on the 2026-09-25 mpl_arena_a log");
    const u64 arena = static_cast<u64>(echo::rad_hash("mpl_arena_a"));
    check(arena == 0x576ED3F8428EBC4BULL, "rad_hash(\"mpl_arena_a\") is the level id the log prints");

    std::ifstream in(fixture, std::ios::binary);
    check(static_cast<bool>(in), "fixture opened: " + fixture.string());
    std::vector<std::string> first_seen;
    std::map<std::string, int> counts;
    int                        wrong_level_map_loaded = 0;
    std::string                line;
    int                        lines = 0;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        ++lines;
        if (const echo::dist::Marker* m = echo::dist::classify_log_line(line, arena)) {
            if (counts[std::string(m->id)]++ == 0) first_seen.emplace_back(m->id);
        }
        if (const echo::dist::Marker* m = echo::dist::classify_log_line(line, 0x3F9915D3001DC28EULL + 1); m && m->id == "map_loaded") {
            ++wrong_level_map_loaded;
        }
    }
    std::string order;
    for (const std::string& id : first_seen) order += id + " ";
    std::printf("  %d lines; first-seen order: %s\n", lines, order.c_str());
    const std::vector<std::string> progress = {"cl_args", "loading_global", "session_start", "loading_map", "map_loaded", "in_game", "spawned"};
    check(first_seen == progress, "progress markers appear once each in launch order, and no failure marker fires");
    check(counts["map_loaded"] == 1, "map_loaded fires once: the root, menu and global_mp loads are not ours");
    check(counts["spawned"] >= 1, "spawned: " + std::to_string(counts["spawned"]) + " players");
    check(wrong_level_map_loaded == 0, "control: with another level id, map_loaded never fires");

    const echo::dist::Marker* failure = echo::dist::classify_log_line(
        "[x]: 'CFoo.0x1' has already been loaded and cannot apply the package manifest.", arena);
    check(failure && failure->id == "already_loaded" && failure->kind == echo::dist::MarkerKind::Failure,
          "the override-too-late line is a Failure with a sentence");
    // DIAG_CUSTOM_LOAD: the two lines of a refused level, as the game wrote them for CUSTOM_FS.
    const echo::dist::Marker* load_failed = echo::dist::classify_log_line("[20:16:28]: [NETGAME] Failed to load level", arena);
    check(load_failed && load_failed->id == "level_load_failed" && load_failed->kind == echo::dist::MarkerKind::Failure,
          "'Failed to load level' is the level_load_failed Failure that ends a rung at once");
    const echo::dist::Marker* missing = echo::dist::classify_log_line(
        "  - 0x2FDA8A8C4D75508F: Missing actor with nodeid 0xB3427FDF01698206", arena);
    check(missing && missing->id == "missing_actor" && missing->kind == echo::dist::MarkerKind::Failure,
          "'Missing actor with nodeid' is the missing_actor Failure");
    const echo::dist::Marker* server = echo::dist::classify_log_line("[x]: Dedicated server failed to load level", arena);
    check(server && server->id == "server_load_failed", "control: the dedicated-server line stays server_load_failed");

    // EchoMapLoader.log lines as D2 writes them (D2 report section 3).
    const std::pair<const char*, const char*> loader_lines[] = {
        {"loader.attach EchoMapLoader api=1 build=d2", "loader_attached"},
        {"loader.levelload fire=1 level=0x43934C379CF1E366 (r14_glb_global_root)", "root_fire"},
        {"loader.mount.result AddManifestPackage(aggr=0x1f00, H=0x9A1B2C3D4E5F6071 map=emk2_ovr_probe.kfclvl kind=adds) rc=0 -> MERGED",
         "mount_merged"},
        {"loader.mount.result AddManifestPackage(aggr=0x1f00, H=0x9A1B2C3D4E5F6071 map=emk2_ovr_probe.kfclvl kind=adds) rc=5 -> NOT MERGED",
         "mount_not_merged"},
        {"loader.mount.deferred fire=1 level=0x576ED3F8428EBC4B", "mount_deferred"},
        {"loader.map.refused emk2_bad.kfclvl: manifest name does not match the file", "loader_refused"},
        {"loader.redirect.refused manifests/0x1 -> cache: sha256 mismatch", "loader_refused"},
        {"loader.overrides.skipped emk2_ovr_b.kfclvl: not the active map", "overrides_skipped"},
    };
    int loader_ok = 0;
    for (const auto& [text, id] : loader_lines) {
        const echo::dist::Marker* m = echo::dist::classify_log_line(text, arena);
        loader_ok += m != nullptr && m->id == id;
        if (m == nullptr || m->id != id) std::printf("       %s -> %s\n", text, m ? std::string(m->id).c_str() : "none");
    }
    check(loader_ok == static_cast<int>(std::size(loader_lines)), "D2's loader log lines carry their markers (NOT MERGED is not MERGED)");
}

// ── 3. log tail, launch line, batch file ───────────────────────────────────────────────────────
void test_plumbing(const fs::path& scratch, const fs::path& batch_file) {
    section("3. log tail, launch line, L0 batch file");
    const fs::path log = scratch / "tail.log";
    fs::remove(log);
    echo::dist::LogTail tail(log);
    check(tail.poll().empty(), "a log that does not exist yet gives no lines");
    {
        std::ofstream out(log, std::ios::binary);
        out << "one\r\ntw";
    }
    const auto first = tail.poll();
    {
        std::ofstream out(log, std::ios::binary | std::ios::app);
        out << "o\r\nthree\n";
    }
    const auto second = tail.poll();
    check(first == std::vector<std::string>{"one"} && second == std::vector<std::string>{"two", "three"},
          "whole lines only, CRLF stripped, a split line joined across polls");

    echo::dist::LaunchRequest request{"X:\\game", "mpl_arena_a", "echo_arena"};
    const std::wstring line = echo::dist::launch_arguments(request);
    check(line == L"-region usc -offline -windowed -level mpl_arena_a -gametype echo_arena -loginhost 127.0.0.1"
                  L" -confighost 127.0.0.1 -radserverdbhost 127.0.0.1 -servermanagerhost 127.0.0.1",
          "the launch line is nEVR's -offline profile, never -testmap");
    const auto has_switch = [&line](std::wstring_view flag) {
        const std::wstring padded = L" " + line + L" ";
        return padded.find(L" " + std::wstring(flag) + L" ") != std::wstring::npos;
    };
    check(!has_switch(L"-noovr") && !has_switch(L"-kfclvl") && !has_switch(L"-lobbyteam"),
          "-noovr, -kfclvl and -lobbyteam are never passed by default");
    for (const int team : {1, 2}) {
        echo::dist::LaunchRequest teamed = request;
        teamed.lobby_team = team;
        check(echo::dist::launch_arguments(teamed) == line + L" -lobbyteam " + std::to_wstring(team),
              "lobby_team " + std::to_string(team) + " appends exactly -lobbyteam " + std::to_string(team));
    }
    echo::dist::LaunchRequest odd_team = request;
    odd_team.lobby_team = 3;
    check(echo::dist::launch_arguments(odd_team) == line, "lobby_team 3 is not a team and passes nothing");
    request.testmap = false;
    check(echo::dist::launch_arguments(request) == line && echo::dist::launch_environment(request).empty(),
          "a control rung that is not a test launch has the same line and no ECHOMAPS_TESTMAP");
    request = {"X:\\game", "mpl_arena_a", "echo_arena"};
    request.level = "mpl_arena_a -server";
    const auto flagged_level = echo::dist::launch_game(request);
    check(!flagged_level.has_value() && has_code(flagged_level.diagnostics(), "PLAY.LEVEL"),
          "a level carrying an extra flag is refused, not launched (saw " + codes_of(flagged_level.diagnostics()) + ")");
    check(echo::dist::gametype_for_preset("Arena") == "echo_arena" && echo::dist::gametype_for_preset("Combat") == "echo_combat" &&
              echo::dist::gametype_for_preset("Social") == "Social_2.0",
          "rules presets map to gametypes");

    const echo::Result<Batch> batch = read_batch(batch_file);
    check(batch.has_value(), "the L0 batch file parses: " + batch_file.string());
    if (!batch.has_value()) {
        for (const echo::Diagnostic& d : batch.diagnostics()) std::printf("       %s\n", d.message.c_str());
    }
    write_text(scratch / "bad.tsv", "0\tmpl_arena_a\techo_arena\t-\t-\tin_gaem\t-\t10\t90\t-\tsee it\n");
    const echo::Result<Batch> misspelt = read_batch(scratch / "bad.tsv");
    check(!misspelt.has_value() && has_code(misspelt.diagnostics(), "ECHO_PLAY.UNKNOWN_MARKER"),
          "a misspelt marker id is refused (saw " + codes_of(misspelt.diagnostics()) + ")");
    check(batch.has_value() && std::all_of(batch.value().rungs.begin(), batch.value().rungs.end(),
                                           [](const Rung& r) { return r.extras == 0; }),
          "an 11-column batch adds no switch");

    write_text(scratch / "flagged.tsv",
               "p\tmpl_arena_a\tSocial_2.0\t-\t-\tin_game\t-\t10\t90\t-\tsee it\tcapturevp2\t-\tl1_mpl_arena_a.tsv\n");
    const echo::Result<Batch> flagged = read_batch(scratch / "flagged.tsv");
    check(flagged.has_value() && flagged.value().rungs[0].extras == echo::dist::kOfflineCaptureVp2 &&
              flagged.value().rungs[0].pose_files == std::vector<std::string>{"l1_mpl_arena_a.tsv"},
          "the flags column reads capturevp2, the poses column its pose file");
    if (flagged.has_value()) {
        const Rung&               rung = flagged.value().rungs[0];
        echo::dist::LaunchRequest launch{"X:\\game", rung.level, rung.gametype, {}, {}, rung.extras};
        const std::wstring        args_line = echo::dist::launch_arguments(launch);
        const auto count = [&args_line](std::wstring_view token) {
            size_t n = 0;
            for (size_t at = args_line.find(token); at != std::wstring::npos; at = args_line.find(token, at + 1)) ++n;
            return n;
        };
        std::string ascii;
        for (const wchar_t c : args_line) ascii += static_cast<char>(c);   // the launch line is ASCII by construction
        check(count(L"-testmap") == 0 && count(L" -windowed ") == 1 && count(L" -capturevp2") == 1 &&
                  count(L"-noovr") == 0 && count(L"-kfclvl") == 0 && count(L"-loginhost 127.0.0.1") == 1,
              "a flagged rung is still nEVR's profile plus -capturevp2 once, and no -testmap, -noovr or -kfclvl: " + ascii);
        launch.extras = 0;
        check(echo::dist::launch_arguments(launch).find(L"-capturevp2") == std::wstring::npos, "no flags, no -capturevp2");
    }
    write_text(scratch / "testmap.tsv",
               "on\tmpl_arena_a\techo_arena\t-\t-\tin_game\t-\t10\t90\t-\tsee it\t-\ton\n"
               "off\tmpl_arena_a\techo_arena\t-\t-\tin_game\t-\t10\t90\t-\tsee it\t-\toff\n"
               "default\tmpl_arena_a\techo_arena\t-\t-\tin_game\t-\t10\t90\t-\tsee it\t-\t-\n");
    const echo::Result<Batch> per_rung = read_batch(scratch / "testmap.tsv");
    check(per_rung.has_value() && per_rung.value().rungs.size() == 3 && per_rung.value().rungs[0].testmap == true &&
              per_rung.value().rungs[1].testmap == false && !per_rung.value().rungs[2].testmap.has_value(),
          "the testmap column: on, off, or - for the run's default");
    write_text(scratch / "testmap_bad.tsv", "a\tmpl_arena_a\techo_arena\t-\t-\tin_game\t-\t10\t90\t-\tsee it\t-\tyes\n");
    const echo::Result<Batch> testmap_bad = read_batch(scratch / "testmap_bad.tsv");
    check(!testmap_bad.has_value() && has_code(testmap_bad.diagnostics(), "ECHO_PLAY.BATCH_TESTMAP"),
          "a testmap cell other than on, off or - is refused (saw " + codes_of(testmap_bad.diagnostics()) + ")");
    write_text(scratch / "active.tsv", "a\tmpl_arena_a\techo_arena\t-\tenv:emk2_override\tin_game\t-\t10\t90\t-\tsee it\n");
    const echo::Result<Batch> retired = read_batch(scratch / "active.tsv");
    check(!retired.has_value() && has_code(retired.diagnostics(), "ECHO_PLAY.BATCH_ACTIVE", "retired (A17)"),
          "the retired active-map column is refused, not silently ignored (saw " + codes_of(retired.diagnostics()) + ")");
    write_text(scratch / "teamed.tsv", "t\tmpl_arena_a\techo_arena\t-\t-\tin_game\t-\t10\t90\t-\tsee it\tlobbyteam=2\n");
    const echo::Result<Batch> teamed_batch = read_batch(scratch / "teamed.tsv");
    check(teamed_batch.has_value() && teamed_batch.value().rungs.size() == 1 && teamed_batch.value().rungs[0].lobby_team == 2,
          "the flag lobbyteam=2 reads as team 2 (saw " + codes_of(teamed_batch.diagnostics()) + ")");
    for (const char* bad : {"server", "noovr", "capturevp2,noovr", "CAPTUREVP2", "", "lobbyteam=3", "lobbyteam=1,lobbyteam=2", "lobbyteam"}) {
        write_text(scratch / "flagged_bad.tsv",
                   std::string("p\tmpl_arena_a\tSocial_2.0\t-\t-\tin_game\t-\t10\t90\t-\tsee it\t") + bad + "\n");
        const echo::Result<Batch> flagged_bad = read_batch(scratch / "flagged_bad.tsv");
        check(!flagged_bad.has_value() && has_code(flagged_bad.diagnostics(), "ECHO_PLAY.BATCH_FLAGS"),
              std::string("the flag '") + bad + "' is refused (saw " + codes_of(flagged_bad.diagnostics()) + ")");
    }

    const auto refused_as = [&scratch](const std::string& rows, const std::string& code) {
        write_text(scratch / "poses_bad.tsv", rows);
        const echo::Result<Batch> parsed = read_batch(scratch / "poses_bad.tsv");
        return !parsed.has_value() && parsed.diagnostics().front().code == "ECHO_PLAY." + code;
    };
    const std::string rung_cells = "\tmpl_arena_a\tSocial_2.0\t-\t-\tin_game\t-\t10\t90\t-\tsee it\t";
    check(refused_as("C0" + rung_cells + "capturevp2\n", "BATCH_POSES") && refused_as("C0" + rung_cells + "capturevp2\ton\n", "BATCH_POSES") &&
              refused_as("C0" + rung_cells + "capturevp2\ton\t-\n", "BATCH_POSES"),
          "a capturevp2 rung without a poses list is refused: the level never picks its poses");
    check(refused_as("n" + rung_cells + "-\t-\tl1_mpl_arena_a.tsv\n", "BATCH_POSES"), "a rung without capturevp2 that lists poses is refused");
    for (const char* bad : {"C.0", "C 0", "..", "C0/x"}) {
        check(refused_as(std::string(bad) + rung_cells + "capturevp2\t-\tl1_mpl_arena_a.tsv\n", "BATCH_RUNG_ID"),
              std::string("a capturevp2 rung id '") + bad + "' (not a file stem) is refused");
    }
    for (const char* bad : {"sub/a_mpl_arena_a.tsv", "..\\a_mpl_arena_a.tsv", "a_mpl_arena_a.txt", "a.tsv,", "a.tsv,a.tsv", ""}) {
        check(refused_as("C0" + rung_cells + "capturevp2\t-\t" + bad + "\n", "BATCH_POSES"), std::string("the pose list '") + bad + "' is refused");
    }
    check(refused_as("C0" + rung_cells + "capturevp2\t-\ta.tsv\textra\n", "BATCH_COLUMNS"), "a 15th column is refused");

    // FR (L5): a force-replace rung named mpl_arena_a inherited C0's stock tour through the level name.
    write_text(scratch / "same_level.tsv", "rung\tlevel\tgametype\tmaps\tactive\texpect\tforbid\thold_s\ttimeout_s\tshots\tobserve\tflags\ttestmap\tposes\n"
                                           "C0" + rung_cells + "capturevp2\ton\tl1_mpl_arena_a.tsv\n"
                                           "FR" + rung_cells + "capturevp2\ton\tlb3_mpl_arena_a.tsv,asym_mpl_arena_a.tsv\n"
                                           "N0" + rung_cells + "-\t-\n");
    const echo::Result<Batch> same_level = read_batch(scratch / "same_level.tsv");
    check(same_level.has_value() && same_level.value().rungs.size() == 3 &&
              same_level.value().rungs[0].pose_files == std::vector<std::string>{"l1_mpl_arena_a.tsv"} &&
              same_level.value().rungs[1].pose_files == std::vector<std::string>{"lb3_mpl_arena_a.tsv", "asym_mpl_arena_a.tsv"} &&
              same_level.value().rungs[2].pose_files.empty(),
          "two capturevp2 rungs on one level keep their own pose lists, in the listed order");

    echo::dist::LaunchRequest posed{"X:\\game", "mpl_arena_a", "Social_2.0", "X:\\run\\FR\\EchoMaps", {}, echo::dist::kOfflineCaptureVp2};
    posed.pose_set = "FR";
    using Variables = std::vector<std::pair<std::wstring, std::wstring>>;
    check(echo::dist::launch_environment(posed) == Variables{{L"ECHOMAPS_ROOT", L"X:\\run\\FR\\EchoMaps"}, {L"ECHOPOSERIG_POSES", L"FR"}},
          "a rig launch adds ECHOPOSERIG_POSES=<rung id> beside ECHOMAPS_ROOT");
    posed.pose_set.clear();
    check(echo::dist::launch_environment(posed) == Variables{{L"ECHOMAPS_ROOT", L"X:\\run\\FR\\EchoMaps"}}, "no pose set, no ECHOPOSERIG_POSES");
    posed.pose_set = "..\\C0";
    const auto unsafe = echo::dist::launch_game(posed);
    check(!unsafe.has_value() && unsafe.diagnostics().front().code.ends_with("POSE_SET"), "a pose set that is not a file stem is refused, not launched");
}

// ── 4. the network guard's detection ───────────────────────────────────────────────────────────
echo::dist::SocketRow socket_row(bool udp, bool v6, u32 pid, u32 state, const char* local, u16 local_port, const char* remote = nullptr,
                                 u16 remote_port = 0) {
    echo::dist::SocketRow row{udp, v6, pid, state, {}, local_port, {}, remote_port};
    inet_pton(v6 ? AF_INET6 : AF_INET, local, row.local.data());
    if (remote != nullptr) inet_pton(v6 ? AF_INET6 : AF_INET, remote, row.remote.data());
    return row;
}

void test_judge() {
    section("4a. the network judge on constructed socket tables");
    constexpr u32 kListen = 2, kEstablished = 5, kTimeWait = 11;   // MIB_TCP_STATE_*
    const u32     tree[] = {100, 200};                              // the game and its child
    const std::vector<echo::dist::SocketRow> rows = {
        socket_row(false, false, 100, kListen, "0.0.0.0", 6000),
        socket_row(false, false, 0, kTimeWait, "10.0.0.5", 6000, "203.0.113.5", 4000),   // closed between scans
        socket_row(false, false, 200, kEstablished, "10.0.0.5", 50001, "198.51.100.7", 443),   // the child
        socket_row(false, false, 300, kEstablished, "10.0.0.5", 50002, "198.51.100.8", 443),   // another program
        socket_row(false, false, 0, kTimeWait, "10.0.0.5", 50003, "203.0.113.9", 80),        // not the game's port
        socket_row(false, false, 100, kEstablished, "127.0.0.1", 50004, "127.0.0.1", 6001),
        socket_row(false, true, 100, kEstablished, "::1", 50005, "::ffff:127.0.0.1", 6001),
        socket_row(true, false, 100, 0, "0.0.0.0", 6792),
        socket_row(true, true, 100, 0, "::", 6792),
        socket_row(true, false, 100, 0, "192.168.1.20", 5000),
        socket_row(true, false, 100, 0, "127.0.0.1", 7000),
    };
    echo::dist::NetJudge judge;
    const echo::dist::NetFindings first = judge.judge(rows, tree);
    for (const std::string& c : first.contacts) std::printf("       contact: %s\n", c.c_str());
    for (const std::string& n : first.notes) std::printf("       note:    %s\n", n.c_str());
    const auto has = [](const std::vector<std::string>& lines, std::string_view text) {
        return std::any_of(lines.begin(), lines.end(), [&](const std::string& l) { return l.find(text) != std::string::npos; });
    };
    check(first.contacts.size() == 3, "three contacts: the TIME_WAIT on the game's port, the child's connection, the specific UDP bind");
    check(has(first.contacts, "203.0.113.5:4000 TIME_WAIT") && has(first.contacts, "closed between scans"),
          "a connection gone to TIME_WAIT (pid 0) on a port the game held counts");
    check(has(first.contacts, "198.51.100.7:443 ESTABLISHED (pid 200)"), "a child process's connection counts");
    check(has(first.contacts, "udp 192.168.1.20:5000"), "a UDP socket bound to a specific non-loopback address counts");
    check(!has(first.contacts, "198.51.100.8") && !has(first.contacts, "203.0.113.9") && !has(first.contacts, "127.0.0.1"),
          "another program's rows, a TIME_WAIT on a port the game never held, and loopback do not count");
    check(first.notes.size() == 2 && has(first.notes, "0.0.0.0:6792") && has(first.notes, "[::]:6792"),
          "wildcard UDP binds (v4 and v6) are logged, not killed");
    const echo::dist::NetFindings second = judge.judge(rows, tree);
    check(second.contacts.empty() && second.notes.empty(), "each finding is reported once");
}

void test_peers() {
    section("4. non_loopback_peers on this process");
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
    SOCKET      listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in local{};
    local.sin_family = AF_INET;
    inet_pton(AF_INET, "127.0.0.1", &local.sin_addr);
    bind(listener, reinterpret_cast<sockaddr*>(&local), sizeof local);
    listen(listener, 1);
    int len = sizeof local;
    getsockname(listener, reinterpret_cast<sockaddr*>(&local), &len);
    SOCKET loop = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    connect(loop, reinterpret_cast<sockaddr*>(&local), sizeof local);
    const u32 pid = GetCurrentProcessId();
    check(echo::dist::non_loopback_peers(pid).empty(), "a loopback connection and a listener are not peers");

    SOCKET      out = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    u_long      nonblocking = 1;
    ioctlsocket(out, FIONBIO, &nonblocking);
    sockaddr_in remote{};
    remote.sin_family = AF_INET;
    remote.sin_port = htons(778);
    inet_pton(AF_INET, "192.0.2.1", &remote.sin_addr);
    connect(out, reinterpret_cast<sockaddr*>(&remote), sizeof remote);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const std::vector<std::string> peers = echo::dist::non_loopback_peers(pid);
    check(peers.size() == 1 && peers[0].starts_with("192.0.2.1:778"), "a connection attempt to 192.0.2.1:778 is reported: " +
                                                                           (peers.empty() ? std::string("none") : peers[0]));
    closesocket(out);

    SOCKET      udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in udp_local{};
    udp_local.sin_family = AF_INET;
    inet_pton(AF_INET, "127.0.0.1", &udp_local.sin_addr);
    bind(udp, reinterpret_cast<sockaddr*>(&udp_local), sizeof udp_local);
    len = sizeof udp_local;
    getsockname(udp, reinterpret_cast<sockaddr*>(&udp_local), &len);
    const auto rows = echo::dist::read_socket_tables();
    const bool udp_seen = rows && std::any_of(rows->begin(), rows->end(), [&](const echo::dist::SocketRow& r) {
        return r.udp && r.pid == pid && r.local_port == ntohs(udp_local.sin_port);
    });
    check(udp_seen, "the UDP table is read: this process's loopback UDP socket is in it");
    check(echo::dist::non_loopback_peers(pid).empty(), "a loopback UDP socket is neither a contact nor a note");
    closesocket(udp);
    closesocket(loop);
    closesocket(listener);
}

// ── 5. the runner against the dummy game ───────────────────────────────────────────────────────
void test_runner(const fs::path& scratch, const fs::path& self_exe, const fs::path& map_file, const fs::path& scripted_map_file) {
    section("5. batch runner against a dummy echovr.exe (kill and abort paths)");
    const fs::path install = scratch / "fake_install";
    fs::remove_all(install);
    fs::create_directories(install / "bin" / "win10" / "plugins");
    fs::create_directories(install / "_local" / "r14logs");
    fs::copy_file(self_exe, install / "bin" / "win10" / "echovr.exe");
    write_text(install / "bin" / "win10" / "plugins" / "rlay.dll", "not a real plugin");
    const fs::path dummy = install / "bin" / "win10" / "echovr.exe";
    SetEnvironmentVariableW(L"ECHO_PLAY_DUMMY", L"1");

    // The launch rungs use a map without a graph DLL: the selftest's DLL is noise, so the host-load gate
    // (exercised on its own below) must refuse it whatever nodes= names.
    const fs::path map_copy = scratch / "dummy_ok.kfclvl";
    fs::copy_file(map_file, map_copy, fs::copy_options::overwrite_existing);
    const fs::path scripted_copy = scratch / "dummy_scripted.kfclvl";
    fs::copy_file(scripted_map_file, scripted_copy, fs::copy_options::overwrite_existing);
    write_text(scratch / "MANIFEST.tsv", "dummy_ok\t" + sha256_of_file(map_copy) + "\ndummy_scripted\t" + sha256_of_file(scripted_copy) + "\n");
    const fs::path batch_file = scratch / "dummy.tsv";
    write_text(batch_file,
               "# rung\tlevel\tgametype\tmaps\tactive\texpect\tforbid\thold_s\ttimeout_s\tshots\tobserve\n"
               "ok\tdummy_ok\tSocial_2.0\tdummy_ok.kfclvl\t-\tcl_args,mount_merged,map_loaded,in_game,spawned\talready_loaded\t1.5\t10\t0.5\tall green\n"
               "fail\tdummy_fail\tSocial_2.0\t-\t-\tin_game\talready_loaded\t0.5\t10\t-\tforbid fires\n"
               "hang\tdummy_hang\tSocial_2.0\t-\t-\tin_game\t-\t1\t2\t-\ttimeout\n"
               "exit\tdummy_exit\tSocial_2.0\t-\t-\tin_game\texited\t1\t10\t-\texits early\n"
               "net\tdummy_net\tSocial_2.0\t-\t-\tin_game\t-\t1\t10\t-\tkilled on the peer\n"
               "after\tdummy_ok\tSocial_2.0\t-\t-\tin_game\t-\t1\t10\t-\tmust never launch: the batch stopped at net\n");
    const echo::Result<Batch> batch = read_batch(batch_file);
    check(batch.has_value(), "the dummy batch parses");
    if (!batch.has_value()) return;

    RunOptions options{install, scratch / "out_refused", dummy, false, false, 1};
    const auto unstaged = run_batch(batch.value(), options);
    check(!unstaged.has_value() && has_code(unstaged.diagnostics(), "ECHO_PLAY.NOT_STAGING"),
          "refuses an install without " + std::string(kStagingMarker) + " (saw " + codes_of(unstaged.diagnostics()) + ")");
    write_text(install / kStagingMarker, "staging copy for echo_play selftest\n");
    options.install_root = "C:\\Program Files\\Oculus\\Software\\Software\\ready-at-dawn-echo-arena";
    const auto live = run_batch(batch.value(), options);
    check(!live.has_value() && has_code(live.diagnostics(), "ECHO_PLAY.LIVE_INSTALL"),
          "refuses the live C: install (saw " + codes_of(live.diagnostics()) + ")");
    options.real_install_manifest = scratch / "no_such_manifest.tsv";
    const auto live_no_manifest = run_batch(batch.value(), options);
    check(!live_no_manifest.has_value() && has_code(live_no_manifest.diagnostics(), "ECHO_PLAY.REAL_INSTALL_MANIFEST"),
          "--allow-real-install with no manifest still refuses the live install (saw " + codes_of(live_no_manifest.diagnostics()) + ")");
    options.real_install_manifest.clear();
    options.install_root = install;

    {   // the real-install opt-in's manifest and backup rules, exercised on the fake install
        const fs::path real = scratch / "real_optin";
        fs::create_directories(real / "backup");
        const fs::path    plugin = install / "bin" / "win10" / "plugins" / "rlay.dll";
        const std::string plugin_hash = sha256_of_file(plugin);
        const fs::path    manifest = real / "pre_manifest.tsv";
        write_text(manifest, sha256_of_file(dummy) + "\t1\t" + fs::absolute(dummy).string() + "\n" + plugin_hash + "\t17\t" +
                                 fs::absolute(plugin).string() + "\n");
        check(check_real_install(install, manifest).empty(), "real-install opt-in: a manifest of this install, nothing replaced, passes");
        const auto missing = check_real_install(install, real / "missing.tsv");
        check(has_code(missing, "ECHO_PLAY.REAL_INSTALL_MANIFEST", "needs the pre-staging sha256 manifest"),
              "real-install opt-in: a missing manifest refuses (saw " + codes_of(missing) + ")");
        const fs::path outside = real / "outside.tsv";
        write_text(outside, plugin_hash + "\t" + fs::absolute(manifest).string() + "\n");
        const auto other_folder = check_real_install(install, outside);
        check(has_code(other_folder, "ECHO_PLAY.REAL_INSTALL_MANIFEST", "lists a file outside the install"),
              "real-install opt-in: a manifest of another folder refuses (saw " + codes_of(other_folder) + ")");
        const fs::path no_exe = real / "no_exe.tsv";
        write_text(no_exe, plugin_hash + "\t" + fs::absolute(plugin).string() + "\n");
        const auto without_exe = check_real_install(install, no_exe);
        check(has_code(without_exe, "ECHO_PLAY.REAL_INSTALL_MANIFEST", "does not list bin\\win10\\echovr.exe"),
              "real-install opt-in: a manifest without bin\\win10\\echovr.exe refuses (saw " + codes_of(without_exe) + ")");
        fs::copy_file(plugin, real / "plugin.orig", fs::copy_options::overwrite_existing);
        write_text(plugin, "replaced by staging");
        const auto no_backup = check_real_install(install, manifest);
        check(!no_backup.empty() && no_backup.front().code == "ECHO_PLAY.REAL_INSTALL_NO_BACKUP",
              "real-install opt-in: a replaced plugin without its backup refuses");
        fs::copy_file(real / "plugin.orig", real / "backup" / "rlay.dll", fs::copy_options::overwrite_existing);
        check(check_real_install(install, manifest).empty(), "real-install opt-in: a replaced plugin with its backup passes");
        fs::copy_file(real / "plugin.orig", plugin, fs::copy_options::overwrite_existing);
    }

    {   // kill_on_close: closing the last job handle ends the game; without it the game outlives the handle
        const auto outlives = [&](bool kill_on_close) {
            echo::dist::LaunchRequest hang{install, "dummy_hang", "Social_2.0", {}, dummy};
            hang.kill_on_close = kill_on_close;
            HANDLE watched = nullptr;
            {
                echo::Result<echo::dist::GameProcess> game = echo::dist::launch_game(hang);
                if (!game.has_value()) return std::optional<bool>{};
                watched = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, game.value().pid());
                if (watched == nullptr) {
                    game.value().kill();
                    return std::optional<bool>{};
                }
            }
            const bool alive = WaitForSingleObject(watched, kill_on_close ? 10000 : 1000) == WAIT_TIMEOUT;
            if (alive) {
                TerminateProcess(watched, 1);
                WaitForSingleObject(watched, 10000);
            }
            CloseHandle(watched);
            return std::optional<bool>{alive};
        };
        const std::optional<bool> killed = outlives(true);
        check(killed == false, "kill_on_close: the game ends when its GameProcess (the last job handle) is destroyed");
        const std::optional<bool> kept = outlives(false);
        check(kept == true, "control: without kill_on_close the game outlives its GameProcess");
    }

    options.out_dir = scratch / "out_disk";
    options.min_free_gb = 1e9;
    const auto disk = run_batch(batch.value(), options);
    check(disk.has_value() && result_of(read_summary(options.out_dir / "summary.tsv"), "ok disk") == "ABORT",
          "aborts before launching when free space is below the limit");
    options.min_free_gb = 1;

    options.out_dir = scratch / "out_dry";
    options.dry_run = true;
    const auto dry = run_batch(batch.value(), options);
    const auto dry_rows = read_summary(options.out_dir / "summary.tsv");
    check(dry.has_value() && result_of(dry_rows, "ok launch") == "DRY" && result_of(dry_rows, "batch install unchanged") == "PASS" &&
              fs::exists(options.out_dir / "ok" / "EchoMaps" / "maps" / "dummy_ok.kfclvl"),
          "dry run: every offline step, the map installed into the rung's own root, no launch");
    check(result_of(dry_rows, "ok map dummy_ok") == "OK", "dry run: the map's sha256 matches its MANIFEST row");

    {   // K1 (SCREENUI-19): under -testmap the loader reads only maps\.testmap, so a sub-level left in maps\ was never found
        const fs::path sub_level = scratch / "dummy_ok_mpl_lobby_b_arena.kfclvl";
        fs::copy_file(map_copy, sub_level, fs::copy_options::overwrite_existing);
        write_text(scratch / "family.tsv", "fam\tdummy_ok\tSocial_2.0\tdummy_ok.kfclvl,dummy_ok_mpl_lobby_b_arena.kfclvl\t-\tin_game\t-\t1\t10\t-\tsee it\t-\ton\n");
        const echo::Result<Batch> family = read_batch(scratch / "family.tsv");
        check(family.has_value() && family.value().rungs.size() == 1 && family.value().rungs[0].testmap == true, "the family batch parses");
        RunOptions family_options = options;
        family_options.out_dir = scratch / "out_family";
        if (family.has_value()) (void)run_batch(family.value(), family_options);
        const fs::path maps = family_options.out_dir / "fam" / "EchoMaps" / "maps";
        check(fs::exists(maps / ".testmap" / "dummy_ok.kfclvl") && fs::exists(maps / ".testmap" / "dummy_ok_mpl_lobby_b_arena.kfclvl"),
              "testmap rung: the level map and its sub-level are both staged in maps\\.testmap, where a -testmap launch reads");
        check(!fs::exists(maps / "dummy_ok.kfclvl") && !fs::exists(maps / "dummy_ok_mpl_lobby_b_arena.kfclvl"),
              "testmap rung: nothing is left in maps\\, which a -testmap launch never indexes");
    }

    {   // the host-load gate on a map that carries a graph DLL
        const std::string cells = "\tdummy_scripted\tSocial_2.0\tdummy_scripted.kfclvl\t-\tin_game\t-\t1\t10\t-\tsee it\t";
        write_text(scratch / "gate.tsv", "unnamed" + cells + "-\n" + "named" + cells + "nodes=DelayNode+DebugPrintNode\n" + "carried_named" + cells +
                                             "nodes=DelayNode+DebugPrintNode,carried=0000000000abcdef\n" + "stray" + cells +
                                             "nodes=DelayNode,carried=00000000000000ff\n");
        const echo::Result<Batch> gate = read_batch(scratch / "gate.tsv");
        check(gate.has_value() && gate.value().rungs.size() == 4 &&
                  gate.value().rungs[1].script_nodes == std::vector<std::string>{"DelayNode", "DebugPrintNode"} &&
                  gate.value().rungs[2].carried_scripts == std::vector<std::string>{"0000000000abcdef"},
              "the gate batch parses; nodes= lists the node classes, carried= the stock script assets");
        RunOptions gate_options = options;
        gate_options.out_dir = scratch / "out_gate";
        if (gate.has_value()) (void)run_batch(gate.value(), gate_options);
        const auto gate_rows = read_summary(gate_options.out_dir / "summary.tsv");
        const auto detail_of = [&gate_rows](const std::string& key) {
            const auto it = gate_rows.find(key);
            return it == gate_rows.end() ? std::string("missing") : it->second[1];
        };
        const std::string dll_row = " host-load 0000000000abcdef.dll";
        check(result_of(gate_rows, "unnamed map dummy_scripted") == "OK" && result_of(gate_rows, "unnamed" + dll_row) == "FAIL" &&
                  detail_of("unnamed" + dll_row).find("nodes=<Class>+<Class>") != std::string::npos &&
                  result_of(gate_rows, "unnamed launch") == "missing",
              "host-load gate: a graph DLL without nodes= fails its rung before the launch (" + detail_of("unnamed" + dll_row) + ")");
        check(result_of(gate_rows, "named" + dll_row) == "FAIL" && detail_of("named" + dll_row).find("pe_validate") != std::string::npos &&
                  result_of(gate_rows, "named launch") == "missing",
              "host-load gate: mod_load refuses a DLL that is not a graph module, so the rung never launches (" + detail_of("named" + dll_row) + ")");
        check(result_of(gate_rows, "carried_named" + dll_row) == "FAIL" && detail_of("carried_named" + dll_row).find("pe_validate") != std::string::npos &&
                  result_of(gate_rows, "carried_named launch") == "missing",
              "host-load gate: carried= keeps every ABI check; a DLL that is not a graph module still never launches");
        check(result_of(gate_rows, "stray carried 00000000000000ff") == "FAIL" && result_of(gate_rows, "stray launch") == "missing",
              "host-load gate: carried= naming a DLL the map does not carry fails the rung before the launch");
        write_text(scratch / "gate_bad.tsv", "bad" + cells + "nodes=DelayNode,carried=A36BACAE3A565793\n");
        check(!read_batch(scratch / "gate_bad.tsv").has_value(), "carried= refuses an asset that is not 16 lowercase hex digits");
    }

    {   // pose sets are per rung: FR shares C0's level and must not inherit its tour (L5 DIAG_FR cause 5)
        const fs::path poses = scratch / "poses";
        fs::remove_all(poses);
        fs::create_directories(poses);
        write_text(poses / "l1_mpl_arena_a.tsv", "# stock tour\nt1\t0,0,0,0,0,0,1,1.09\nt2\t1,0,0,0,0,0,1,1.09\nt3\t2,0,0,0,0,0,1,1.09\n");
        write_text(poses / "lb3_mpl_arena_a.tsv", "b1\t0,0,0,0,0,0,1,1.09\nb2\t1,0,0,0,0,0,1,1.09\n");
        write_text(poses / "decoy_mpl_arena_a.tsv", "d1\t0,0,0,0,0,0,1,1.09\nd2\t0,0,0,0,0,0,1,1.09\nd3\t0,0,0,0,0,0,1,1.09\nd4\t0,0,0,0,0,0,1,1.09\n");
        write_text(poses / "empty_mpl_arena_a.tsv", "# no rows\n");
        const std::string cells = "\tdummy_ok\tSocial_2.0\t-\t-\tin_game\t-\t1\t10\t-\tsee it\tcapturevp2\t-\t";
        write_text(scratch / "rig.tsv", "C0" + cells + "l1_mpl_arena_a.tsv\n" + "FR" + cells + "lb3_mpl_arena_a.tsv\n" + "M" + cells +
                                            "lb3_mpl_arena_a.tsv,gone_mpl_arena_a.tsv\n" + "E" + cells + "empty_mpl_arena_a.tsv\n");
        const echo::Result<Batch> rig = read_batch(scratch / "rig.tsv");
        check(rig.has_value(), "the rig batch parses");
        RunOptions rig_options = options;
        rig_options.out_dir = scratch / "out_rig";
        rig_options.poses_dir = poses;
        if (rig.has_value()) (void)run_batch(rig.value(), rig_options);
        const auto rig_rows = read_summary(rig_options.out_dir / "summary.tsv");
        const auto detail_of = [&rig_rows](const std::string& key) {
            const auto it = rig_rows.find(key);
            return it == rig_rows.end() ? std::string("missing") : it->second[1];
        };
        check(result_of(rig_rows, "C0 poses C0") == "OK" && detail_of("C0 poses C0").starts_with("3 poses: l1_mpl_arena_a.tsv ->") &&
                  result_of(rig_rows, "FR poses FR") == "OK" && detail_of("FR poses FR").starts_with("2 poses: lb3_mpl_arena_a.tsv ->"),
              "dry run: each rig rung counts only the rows of the files it lists (" + detail_of("FR poses FR") + ")");
        // the detail names a scratch path; under a profile folder the deny filter withholds it
        const std::string kWithheld = "(detail withheld by the deny filter)";
        check(result_of(rig_rows, "M poses M") == "FAIL" && (detail_of("M poses M").ends_with(": gone_mpl_arena_a.tsv") || detail_of("M poses M") == kWithheld) &&
                  result_of(rig_rows, "E poses E") == "FAIL" && (detail_of("E poses E").ends_with(": empty_mpl_arena_a.tsv") || detail_of("E poses E") == kWithheld),
              "dry run: a listed pose file that is missing or has no rows fails its rung");
        check(result_of(rig_rows, "batch stage EchoPoseRig\\poses\\C0.tsv") == "OK" &&
                  result_of(rig_rows, "batch stage EchoPoseRig\\poses\\FR.tsv") == "OK" &&
                  result_of(rig_rows, "batch stage EchoPoseRig\\poses\\dummy_ok.tsv") == "missing",
              "dry run: one staged pose file per rig rung, named for the rung, none for the level");
        const auto launch_text = [](const fs::path& rung_dir) {
            std::ifstream      in(rung_dir / "launch.txt");
            std::ostringstream text;
            text << in.rdbuf();
            return text.str();
        };
        const std::string fr_launch = launch_text(rig_options.out_dir / "FR");
        const std::string ok_launch = launch_text(options.out_dir / "ok");
        check(fr_launch.find("\nECHOPOSERIG_POSES=FR\n") != std::string::npos && fr_launch.find("ECHOMAPS_ROOT=") != std::string::npos &&
                  launch_text(rig_options.out_dir / "C0").find("\nECHOPOSERIG_POSES=C0\n") != std::string::npos,
              "launch.txt: each rig rung's game gets ECHOPOSERIG_POSES=<its own id>");
        check(ok_launch.find("ECHOPOSERIG_POSES") == std::string::npos && ok_launch.find("ECHOMAPS_ROOT=") != std::string::npos,
              "launch.txt: a rung without capturevp2 gets no ECHOPOSERIG_POSES");
    }
    options.dry_run = false;

    options.out_dir = scratch / "out_run";
    options.block_network = true;
    const auto started = std::chrono::steady_clock::now();
    const auto run = run_batch(batch.value(), options);
    std::printf("  batch ran in %.1f s\n", std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
    const auto rows = read_summary(options.out_dir / "summary.tsv");
    check(run.has_value(), "the batch ran");
    for (const char* id : {"cl_args", "mount_merged", "map_loaded", "in_game", "spawned"}) {
        check(result_of(rows, std::string("ok expect ") + id) == "PASS", std::string("ok: ") + id + " seen");
    }
    check(result_of(rows, "ok shot shot_000.5s.bmp") == "INFO" && fs::exists(options.out_dir / "ok" / "shot_000.5s.bmp"),
          "ok: screenshot of the game window captured");
    const auto bmp_size = [](const fs::path& bmp) {
        std::ifstream in(bmp, std::ios::binary);
        char          header[26]{};
        in.read(header, sizeof header);
        std::int32_t width = 0, height = 0;
        std::memcpy(&width, header + 18, sizeof width);
        std::memcpy(&height, header + 22, sizeof height);
        return in ? size_text({width, height}) : std::string("unreadable");
    };
    const std::string shot_size = bmp_size(options.out_dir / "ok" / "shot_000.5s.bmp");
    check(result_of(rows, "ok window size") == "INFO" && shot_size == size_text(capture_size()),
          "ok: the dummy's 320x200 window is held at the capture size and shot at it (" + shot_size + ")");
    check(result_of(rows, "fail forbid already_loaded") == "FAIL", "fail: the forbidden failure line is caught");
    check(result_of(rows, "net network") == "ABORT" && result_of(rows, "net forbid net_peer") == "FAIL",
          "net: the non-loopback connection attempt killed the game");
    check(run.has_value() && run.value().stop == BatchStop::NetworkContact && run.value().stopped_at == "net" &&
              result_of(rows, "batch network") == "ABORT",
          "net: the whole batch stops, reported as a network-contact abort");
    check(!fs::exists(options.out_dir / "after") && result_of(rows, "after expect in_game") == "missing", "net: the rung after it never launched");
    std::ifstream net_events(options.out_dir / "net" / "events.tsv");
    std::string   net_line;
    double        killed_at = -1;
    while (std::getline(net_events, net_line)) {
        if (net_line.find("\tnet_peer\t") != std::string::npos) killed_at = std::strtod(net_line.c_str(), nullptr);
    }
    check(killed_at >= 0 && killed_at < 3.0, "net: killed " + std::to_string(killed_at) + " s after launch");
    check(result_of(rows, "hang expect in_game") == "FAIL", "hang: killed at the timeout without reaching in game");
    check(result_of(rows, "exit forbid exited") == "FAIL", "exit: the early exit is reported");
    check(result_of(rows, "batch install unchanged") == "PASS", "the install is unchanged after the batch");

    // Each of these stops its batch too; "after" must never launch.
    const auto stopped_batch = [&](const char* name, const char* level, double timeout_s, echo::dist::SocketReader reader) {
        const fs::path file = scratch / (std::string(name) + ".tsv");
        write_text(file, std::string("# rung\tlevel\tgametype\tmaps\tactive\texpect\tforbid\thold_s\ttimeout_s\tshots\tobserve\n") + name + "\t" +
                             level + "\tSocial_2.0\t-\t-\tin_game\t-\t1\t" + std::to_string(timeout_s) +
                             "\t-\tkilled\nafter\tdummy_ok\tSocial_2.0\t-\t-\tin_game\t-\t1\t10\t-\tmust never launch\n");
        RunOptions stop_options = options;
        stop_options.out_dir = scratch / (std::string("out_") + name);
        stop_options.socket_reader = std::move(reader);
        const auto outcome = run_batch(read_batch(file).value(), stop_options);
        const auto stop_rows = read_summary(stop_options.out_dir / "summary.tsv");
        std::ifstream events(stop_options.out_dir / name / "events.tsv");
        std::string   line, guard_lines;
        double        killed = -1;
        while (std::getline(events, line)) {
            if (line.find("\tnet_peer\t") == std::string::npos) continue;
            if (killed < 0) killed = std::strtod(line.c_str(), nullptr);
            guard_lines += line.substr(line.rfind('\t') + 1) + "; ";
        }
        std::printf("       %s: %s\n", name, guard_lines.c_str());
        const bool stopped = outcome.has_value() && outcome.value().stop == BatchStop::NetworkContact && result_of(stop_rows, std::string(name) + " network") == "ABORT" &&
                             !fs::exists(stop_options.out_dir / "after");
        return std::tuple{stopped, killed, guard_lines};
    };
    const auto [blip_stopped, blip_at, blip_lines] = stopped_batch("blip", "dummy_blip", 5, {});
    check(blip_stopped && blip_lines.find("192.0.2.1:778") != std::string::npos,
          "blip: a 40 ms connection attempt is caught (" + std::to_string(blip_at) + " s) and stops the batch");
    const auto [child_stopped, child_at, child_lines] = stopped_batch("child", "dummy_child", 5, {});
    check(child_stopped && child_lines.find("192.0.2.1:778") != std::string::npos,
          "child: a child process's connection attempt is caught (" + std::to_string(child_at) + " s) and stops the batch");
    const auto [closed_stopped, closed_at, closed_lines] =
        stopped_batch("unreadable", "dummy_hang", 5, [] { return std::optional<std::vector<echo::dist::SocketRow>>{}; });
    check(closed_stopped && closed_at >= 0 && closed_at < 3 && closed_lines.find("could not be read") != std::string::npos,
          "fail closed: unreadable socket tables kill the game (" + std::to_string(closed_at) + " s) and stop the batch");

    RunOptions open_options = options;
    open_options.block_network = false;
    open_options.out_dir = scratch / "out_open";
    const fs::path open_file = scratch / "open.tsv";
    write_text(open_file, "# rung\tlevel\tgametype\tmaps\tactive\texpect\tforbid\thold_s\ttimeout_s\tshots\tobserve\n"
                          "net\tdummy_net\tSocial_2.0\t-\t-\t-\t-\t1\t3\t-\tcontact is allowed by default\n"
                          "after\tdummy_ok\tSocial_2.0\t-\t-\tin_game\t-\t1\t10\t-\tlaunches after it\n");
    const auto open_outcome = run_batch(read_batch(open_file).value(), open_options);
    const auto open_rows = read_summary(open_options.out_dir / "summary.tsv");
    std::ifstream open_events(open_options.out_dir / "net" / "events.tsv");
    std::string   open_line;
    bool          open_killed = false;
    while (std::getline(open_events, open_line)) open_killed |= open_line.find("\tnet_peer\t") != std::string::npos;
    check(open_outcome.has_value() && open_outcome.value().stop == BatchStop::Completed && !open_killed &&
              result_of(open_rows, "net network") == "missing" && result_of(open_rows, "net forbid net_peer") == "missing" &&
              result_of(open_rows, "after expect in_game") == "PASS",
          "without --block-network: network contact neither kills the game nor stops the batch");

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W entry{sizeof entry};
    int             left = 0;
    for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry)) {
        left += _wcsicmp(entry.szExeFile, L"echovr.exe") == 0;
    }
    CloseHandle(snapshot);
    check(left == 0, "no echovr.exe is left running");
    SetEnvironmentVariableW(L"ECHO_PLAY_DUMMY", nullptr);
}

}  // namespace

// nevr's game log: <nevr root>\logs\nevr-<UTC start>.jsonl, one record per line. Every line here is made up.
void test_nevr_log(const fs::path& scratch) {
    section("3n. nevr's JSONL game log: location, newest run, record messages");
    const fs::path nevr = scratch / "nevrlog" / "echovr";
    check(echo::dist::nevr_log_dir(nevr / "echomaps") == nevr / "logs", "a nevr loader root's logs are <nevr root>\\logs");
    check(echo::dist::nevr_log_dir(nevr / "content" / "echomaps").empty(), "the old root inside content\\ is not a nevr loader root any more");
    check(echo::dist::nevr_log_dir(scratch / "EchoMaps").empty(), "a loader root outside a nevr layout has none (the r14 fallback)");

    const fs::path logs = nevr / "logs";
    fs::create_directories(logs);
    const auto now = std::chrono::system_clock::now();
    const std::time_t secs = std::chrono::system_clock::to_time_t(now);
    std::tm utc{};
    gmtime_s(&utc, &secs);
    char current[64];
    std::snprintf(current, sizeof current, "nevr-%04d-%02d-%02dT%02d-%02d-%02d.123.jsonl", utc.tm_year + 1900, utc.tm_mon + 1,
                  utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec);
    const char* records =
        "{\"ts\":\"t1\",\"run\":\"r1\",\"level\":\"warn\",\"msg\":\"[NEVR.PLUGIN] EchoMapLoader (EchoMapLoader.dll): missing "
        "NvrPluginGetInfo export \\u2014 optional, continuing\"}\n"
        "{\"ts\":\"t2\",\"fields\":{\"k\":\"v}\",\"n\":[1,{\"x\":\"]\"}]},\"msg\":\"[EVR] [LEVELLOAD] Finished loading level "
        "'0x9005E74E93575C4A' in 431 ms\\n\"}\r\n"
        "{\"msg\":\"[EVR] ====\\n Echo VR\\n====\",\"level\":\"info\"}\n"
        "{\"level\":\"info\",\"msg\":\"[EVR] [NETGAME] User 0x1 (fake) spawned\"}\n"
        "not a record\n"
        "{\"msg\":\"say \\\"hi\\\" \\\\ done\"}\n";
    std::ofstream(logs / current, std::ios::binary) << records;

    echo::dist::LogTail tail(logs / current);
    std::vector<std::string> raw = tail.poll();
    std::vector<std::string> messages;
    for (const std::string& line : raw) {
        for (std::string& m : echo::dist::nevr_log_messages(line)) messages.push_back(std::move(m));
    }
    const std::vector<std::string> expected{
        "[NEVR.PLUGIN] EchoMapLoader (EchoMapLoader.dll): missing NvrPluginGetInfo export \xE2\x80\x94 optional, continuing",
        "[EVR] [LEVELLOAD] Finished loading level '0x9005E74E93575C4A' in 431 ms",
        "[EVR] ====",
        " Echo VR",
        "====",
        "[EVR] [NETGAME] User 0x1 (fake) spawned",
        "say \"hi\" \\ done"};
    check(raw.size() == 6 && messages == expected,
          "each record gives its msg lines: escapes, \\u, nested fields and a non-record line (" + std::to_string(messages.size()) + ")");
    const auto marker_id = [](const std::string& line, std::uint64_t level) {
        const echo::dist::Marker* m = echo::dist::classify_log_line(line, level);
        return m != nullptr ? std::string(m->id) : std::string("-");
    };
    check(messages.size() == expected.size() && marker_id(messages[0], 0) == "plugin_not_loaded" &&
              marker_id(messages[1], 0x9005E74E93575C4Aull) == "map_loaded" && marker_id(messages[5], 0) == "spawned",
          "decoded lines carry their markers: plugin_not_loaded, map_loaded, spawned");
    check(raw.size() == 6 && marker_id(raw[3], 0) != "spawned", "must-fail: the raw record is not readable as an r14 line");
    check(messages.size() == expected.size() && !echo::dist::shareable_log_line(messages[5]) && echo::dist::shareable_log_line(messages[1]),
          "the allow-list still withholds a decoded line naming a user and passes the load line");

    // AFIX-10, Play never noticed that the map had loaded: each launch opens the nevr host's log at the
    // process start and the game's own log about 1.6 s later. The watch took the newest log it saw first, the
    // host's, and never read the game's. Pid, start and record shapes are copied from a real pair.
    section("3n2. a run's nevr logs: the game's, by run id, never the host's or an older run's");
    constexpr std::uint32_t kPid = 38984;
    constexpr std::uint64_t kCreated = 0x1dd84fb9d7dd83dull;   // 2026-12-05 21:00:10.491 UTC
    check(echo::dist::nevr_run_id(kPid, kCreated) == "9848-1dd84fb9d7dd83d", "the run id is <pid>-<start FILETIME> in hex, as on disk");
    check(echo::dist::nevr_log_run("{\"ts\":\"t\",\"run\":\"9848-1dd84fb9d7dd83d\",\"msg\":\"x\"}") == "9848-1dd84fb9d7dd83d" &&
              !echo::dist::nevr_log_run("{\"msg\":\"x\"}") && !echo::dist::nevr_log_run("not a record"),
          "a record's run id is read; none without one");

    const fs::path run_logs = scratch / "nevrlog" / "runlogs";
    fs::remove_all(run_logs);   // the writes below append
    fs::create_directories(run_logs);
    const std::string load = "Finished loading level '0x9005E74E93575C4A' in 431 ms";
    const auto write = [&run_logs](const char* name, const std::string& text) {
        std::ofstream(run_logs / name, std::ios::binary | std::ios::app) << text;
    };
    const auto record = [](const std::string& run, const std::string& msg) {
        return "{\"ts\":\"t\",\"run\":\"" + run + "\",\"level\":\"info\",\"msg\":\"" + msg + "\"}\n";
    };
    write("nevr-2026-12-05T20-46-44.800.jsonl", record("101b8-1dd84f9bc4c1699", "[EVR] [LEVELLOAD] " + load + " (old run)"));
    write("nevr-2026-12-05T21-00-10.491.jsonl",
          "{\"event\":\"host_attach\",\"level\":\"info\",\"pid\":38984,\"run\":\"41ae3791f1274abc\",\"tag\":\"NEVR.HOST\",\"msg\":\"" + load +
              " (host)\"}\n");
    write("nevr-2026-12-05T21-00-11.000.jsonl", record("abcd-1dd84fb9d000000", "[EVR] [LEVELLOAD] " + load + " (other game)"));
    write("nevr-bootstrap.jsonl", record("9848-1dd84fb9d7dd83d", "bootstrap"));

    const auto has = [](const std::vector<std::string>& lines, const std::string& text) {
        return std::find(lines.begin(), lines.end(), text) != lines.end();
    };
    echo::dist::NevrRunLogs follow(run_logs, kPid, kCreated);
    const std::vector<std::string> before = follow.poll();
    check(before.empty() && !follow.newest(), "before the game's log exists: nothing, though the host's log and an older run's are there (" +
                                                  std::to_string(before.size()) + ")");
    write("nevr-2026-12-05T21-00-12.114.jsonl", "{\"ts\":\"t\",\"run\":\"9848-1dd84f");
    check(follow.poll().empty(), "a game log with no whole record yet waits for one");
    write("nevr-2026-12-05T21-00-12.114.jsonl",
          "b9d7dd83d\",\"level\":\"info\",\"src\":\"boot\",\"msg\":\"[NEVR.PATCH] boot log opened run=9848-1dd84fb9d7dd83d\\n\"}\n" +
              record("9848-1dd84fb9d7dd83d", "[EVR] [LEVELLOAD] " + load));
    const std::vector<std::string> game = follow.poll();
    const auto loaded = [&](const std::vector<std::string>& lines) {
        return std::count_if(lines.begin(), lines.end(), [](const std::string& l) {
            const echo::dist::Marker* m = echo::dist::classify_log_line(l, 0x9005E74E93575C4Aull);
            return m != nullptr && m->id == std::string_view("map_loaded");
        });
    };
    check(game.size() == 2 && has(game, "[EVR] [LEVELLOAD] " + load) && loaded(game) == 1,
          "the game's log is found after the host's and its load line reads as map_loaded, once (" + std::to_string(game.size()) + " lines)");
    check(follow.newest() && follow.newest()->filename() == "nevr-2026-12-05T21-00-12.114.jsonl", "newest() names the game's log");

    write("nevr-2026-12-05T21-00-12.114.jsonl", record("9848-1dd84fb9d7dd83d", "[EVR] [NETGAME] spawned later"));
    write("nevr-2026-12-05T21-30-00.000.jsonl", record("9848-1dd84fb9d7dd83d", "[EVR] after rotation"));
    write("nevr-2026-12-05T21-30-01.000.jsonl", record("41ae3791f1274abc", "[EVR] another host log"));
    const std::vector<std::string> later = follow.poll();
    check(later.size() == 2 && has(later, "[EVR] [NETGAME] spawned later") && has(later, "[EVR] after rotation") && loaded(later) == 0,
          "new lines in the game's log and a later log of the same run are followed (" + std::to_string(later.size()) + ")");
    check(follow.newest() && follow.newest()->filename() == "nevr-2026-12-05T21-30-00.000.jsonl", "newest() moves to the later log");

    echo::dist::NevrRunLogs previous_process(run_logs, 0x101b8, 0x1dd84f9bc4c1699);
    const std::vector<std::string> old_run = previous_process.poll();
    check(old_run.size() == 1 && loaded(old_run) == 1, "control: the old run's own follower does read its load line");
}

// privacy_denied must refuse every token of privacy_deny.txt, the list the runner scripts and filtered_tail.py read.
void test_privacy_filter(const fs::path& deny_file) {
    section("4p. the deny filter on game and loader lines");
    std::ifstream in(deny_file);
    std::string token;
    int tokens = 0;
    while (std::getline(in, token)) {
        if (!token.empty() && token.back() == '\r') token.pop_back();
        if (token.empty() || token.front() == '#') continue;
        ++tokens;
        std::string upper = token;
        for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        check(privacy_denied("probe " + token + " line") && privacy_denied("probe " + upper + " line"),
              "a line holding '" + token + "' (either case) is withheld");
    }
    check(tokens == 7, "privacy_deny.txt lists its 7 tokens (" + std::to_string(tokens) + ")");
    check(!privacy_denied("[loader] Finished loading level mpl_arena_a"), "an allow-listed load line passes");
}

int run_selftest(const fs::path& scratch, const fs::path& self_exe) {
    if (!echo::test::claim_scratch(scratch)) return 2;
    const fs::path source = fs::path(ECHO_SOURCE_DIR) / "tools" / "echo_play";
    test_writer(scratch);
    test_markers(source / "testdata" / "r14_2026-09-25_mpl_arena_a.log");
    test_plumbing(scratch, source / "batches" / "L0.tsv");
    test_nevr_log(scratch);
    test_judge();
    test_privacy_filter(source / "privacy_deny.txt");
    test_peers();
    test_runner(scratch, self_exe, scratch / "a" / "emk2_ovr_only.kfclvl", scratch / "a" / "emk2_selftest.kfclvl");
    std::printf("\nSELFTEST %s (%d failed)\n", g_failed == 0 ? "PASS" : "FAIL", g_failed);
    return g_failed == 0 ? 0 : 1;
}

}  // namespace echo_play

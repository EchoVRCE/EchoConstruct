// play_job_tests: the Play button's job end to end against a dummy echovr.exe (echo_play.exe copied
// into a fake install), never the real game. Also measures B8, Play click -> game process started.
//
//   play_job_tests --corpus <dir> --level <stem> --scratch <dir> [--names f] [--roster f] [--levels f]
//
//   play_job_tests --only-test-copy <scratch dir>: which game folders a test copy takes; needs no game files
//
// echo_play.exe and EchoMapLoader.dll are taken from this exe's folder (the build directory).

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <shellapi.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <echo/distribution/game_maps.hpp>
#include <echo/distribution/play.hpp>
#include <echo/evr/test_start.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <ui/controller.hpp>
#include <ui/map_builder.hpp>
#include <shlobj.h>
#include <ui/play_job.hpp>
#include <echo/foundation/work_counters.hpp>

#include "../loader/common/hook_sites.hpp"
#include "evr_fixture.hpp"
#include "stock_fixture.hpp"
#include "scratch_guard.hpp"

namespace echo::ui {
// play_job.cpp: the names a Quest report entry shows (QuestEmitInput::name_of).
std::function<std::string(u64)> quest_row_names(const NameTable&, const model::Document&, std::span<const std::string> known);
}  // namespace echo::ui

namespace fs = std::filesystem;
using namespace echo;
using namespace echo::ui;

namespace {

constexpr const char* kInstallRoot = "C:/Program Files/Oculus/Software/Software/ready-at-dawn-echo-arena";   // read only

int g_failures = 0;

bool has_code(std::span<const Diagnostic> diags, std::string_view code, std::string_view says = {}) {
    return std::any_of(diags.begin(), diags.end(), [&](const Diagnostic& d) {
        return d.code == code && d.message.find(says) != std::string::npos;
    });
}

std::string codes_of(std::span<const Diagnostic> diags) {
    std::string codes;
    for (const Diagnostic& d : diags) codes += (codes.empty() ? "" : ", ") + d.code;
    return codes.empty() ? "no diagnostic" : codes;
}

void check(bool ok, const std::string& what) {
    if (!ok) ++g_failures;
    std::cout << (ok ? "ok   " : "FAIL ") << what << "\n";
}

fs::path exe_dir() {
    wchar_t path[MAX_PATH];
    const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    return fs::path(std::wstring(path, length)).parent_path();
}

// Other play tests refuse while any echovr.exe runs, so no dummy may outlive this process on any
// path, early returns and crashes included. The handle is never closed: process exit closes it.
bool kill_children_on_exit() {
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job == nullptr) return false;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits) ||
        !AssignProcessToJobObject(job, GetCurrentProcess())) {
        CloseHandle(job);
        return false;
    }
    return true;
}

// The pids running this exact file; nullopt when the process list cannot be read.
std::optional<std::vector<DWORD>> processes_running(const fs::path& exe) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return std::nullopt;
    std::vector<DWORD> pids;
    PROCESSENTRY32W    entry{};
    entry.dwSize = sizeof entry;
    for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry)) {
        if (_wcsicmp(entry.szExeFile, exe.filename().c_str()) != 0) continue;
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
        if (process == nullptr) continue;
        wchar_t path[4 * MAX_PATH];
        DWORD   length = static_cast<DWORD>(std::size(path));
        std::error_code ec;
        if (QueryFullProcessImageNameW(process, 0, path, &length) && fs::equivalent(fs::path(std::wstring(path, length)), exe, ec)) {
            pids.push_back(entry.th32ProcessID);
        }
        CloseHandle(process);
    }
    CloseHandle(snapshot);
    return pids;
}

void kill_process(DWORD pid) {
    HANDLE process = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
    if (process == nullptr) return;
    TerminateProcess(process, 1);
    WaitForSingleObject(process, 10000);
    CloseHandle(process);
}

// The one of `exe`'s processes that still runs: an ended one stays listed while its handle is open.
std::optional<DWORD> live_process(const fs::path& exe) {
    for (const DWORD pid : processes_running(exe).value_or(std::vector<DWORD>{})) {
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        DWORD  code = 0;
        const bool runs = process != nullptr && GetExitCodeProcess(process, &code) && code == STILL_ACTIVE;
        if (process != nullptr) CloseHandle(process);
        if (runs) return pid;
    }
    return std::nullopt;
}

// The exit code, or nullopt when it still ran after `wait`; it is closed then.
std::optional<DWORD> run_to_end(std::wstring command_line, const fs::path& folder, DWORD wait) {
    STARTUPINFOW        startup{sizeof startup};
    PROCESS_INFORMATION info{};
    if (!CreateProcessW(nullptr, command_line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, folder.c_str(), &startup, &info)) return 0xFFFFFFFF;
    CloseHandle(info.hThread);
    std::optional<DWORD> code;
    if (WaitForSingleObject(info.hProcess, wait) == WAIT_OBJECT_0) {
        code.emplace();
        GetExitCodeProcess(info.hProcess, &*code);
    } else {
        TerminateProcess(info.hProcess, 1);
        WaitForSingleObject(info.hProcess, 10000);
    }
    CloseHandle(info.hProcess);
    return code;
}

// The stand-in game as the player starts it, without Play. nullopt: it runs.
std::optional<DWORD> normal_start(const fs::path& bin) {
    return run_to_end(L"\"" + (bin / "echovr.exe").native() + L"\" -level mpl_lobby_b2", bin, 2000);
}

// The map loader's own code indexes a maps folder with only this file in it. maploader_host_test ends with 0 when it
// took the map and every row of it resolves.
bool real_loader_takes(const fs::path& map, const fs::path& root) {
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root / "maps");
    fs::copy_file(map, root / "maps" / map.filename(), ec);
    return !ec && run_to_end(L"\"" + (exe_dir() / "maploader_host_test.exe").native() + L"\" --resolve \"" + root.native() + L"\"", exe_dir(), 60000) == 0u;
}

// Play's copy is the exported map under the copy's own name, which the loader wants inside the file too.
bool is_play_copy_of(const fs::path& copy, const fs::path& exported) {
    Result<std::string>       want = dist::read_map_manifest(exported);
    const Result<std::string> got = dist::read_map_manifest(copy);
    if (!want.has_value() || !got.has_value()) return false;
    const std::string name = "\"name\": \"" + echo::path_utf8(exported.stem()) + "\"";
    const std::size_t at = want.value().find(name);
    if (at == std::string::npos) return false;
    return got.value() == want.value().replace(at, name.size(), "\"name\": \"" + echo::path_utf8(copy.stem()) + "\"");
}

void write_text(const fs::path& file, const std::string& text) {
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << text;
}

struct Run {
    JobUpdate all;
    bool      has_line(std::string_view source, std::string_view text) const {
        return std::any_of(all.lines.begin(), all.lines.end(),
                           [&](const JobLine& l) { return l.source == source && l.text.find(text) != std::string::npos; });
    }
    bool has_issue(std::string_view code) const {
        return std::any_of(all.issues.begin(), all.issues.end(), [&](const Issue& i) { return i.code == code; });
    }
    std::string command_line() const {
        for (const JobLine& l : all.lines) {
            if (l.source == "game" && l.text.find("CL Args:") != std::string::npos) return l.text;
        }
        return {};
    }
};

// Polls like the toolbar does, once a frame, until `until` holds, the job ends, or the time is up.
template <class Until>
void pump(PlayJob& job, Run& run, Until until, std::chrono::seconds limit = std::chrono::seconds(180)) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        JobUpdate update = job.poll();
        for (JobLine& line : update.lines) run.all.lines.push_back(std::move(line));
        for (Issue& issue : update.issues) run.all.issues.push_back(std::move(issue));
        if (job.done() || until()) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
}

void pump_to_end(PlayJob& job, Run& run) {
    pump(job, run, [] { return false; });
}

// The file offset of `rva` in a PE64 image, read independently of the product's reader.
std::optional<std::size_t> file_offset(const std::vector<u8>& image, u32 rva) {
    const auto le = [&](std::size_t at, int n) {
        u32 v = 0;
        for (int i = n - 1; i >= 0; --i) v = v << 8 | image[at + i];
        return v;
    };
    const std::size_t nt = le(0x3C, 4);
    const std::size_t table = nt + 24 + le(nt + 20, 2);
    for (std::size_t i = 0; i < le(nt + 6, 2); ++i) {
        const std::size_t row = table + i * 40;
        const u32 va = le(row + 12, 4), raw_size = le(row + 16, 4), raw = le(row + 20, 4);
        if (rva >= va && rva < va + raw_size) return raw + (rva - va);
    }
    return std::nullopt;
}

bool covered_by_a_site(u32 rva) {
    for (const loader::HookSite& s : loader::kHookSites) {
        if (rva >= s.rva && rva < s.rva + s.len) return true;
    }
    return false;
}

// The installed echovr.exe is only read: every variant is a patched copy under scratch.
void test_game_version_on_copies(const fs::path& scratch) {
    const fs::path stock = fs::path(kInstallRoot) / "bin" / "win10" / "echovr.exe";
    Result<std::vector<u8>> read = fs_bytes::read_all_bytes(stock);
    if (!read.has_value()) {
        std::cout << "SKIP game version on copies: no readable echovr.exe in " << kInstallRoot << "\n";
        return;
    }
    const std::vector<u8>& image = read.value();
    const fs::path         dir = scratch / "exe_copies";
    std::error_code        ec;
    fs::create_directories(dir, ec);
    const auto variant = [&](const std::string& name, const std::vector<std::pair<u32, u8>>& writes) {
        std::vector<u8> bytes = image;
        for (const auto& [rva, value] : writes) {
            const std::optional<std::size_t> at = file_offset(bytes, rva);
            if (!at) check(false, name + ": a patched rva is outside every section");
            if (at) bytes[*at] = value;
        }
        const fs::path path = dir / (name + ".exe");
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        dist::GameVersionCheck result = dist::check_game_version(path);
        fs::remove(path, ec);
        for (const std::string& d : result.differences) std::cout << "  " << name << ": " << d << "\n";
        return result;
    };
    const auto byte_at = [&](u32 rva) { return image[file_offset(image, rva).value()]; };

    // No md5 here: the EVR launcher patches bytes of its own that none of our hooks use.
    check(variant("stock", {}).ok(), "game version: a copy of the installed echovr.exe passes");

    const u32 unrelated = 0x4FE050u - 1;   // the byte before CncaGameSpace::Load's entry
    check(!covered_by_a_site(unrelated), "game version: the unrelated byte is outside every hook site");
    const dist::GameVersionCheck unrelated_patch = variant("unrelated_patch", {{unrelated, static_cast<u8>(~byte_at(unrelated))}});
    check(unrelated_patch.ok(), "game version: a copy with one unrelated byte patched passes (its md5 differs)");

    const dist::GameVersionCheck site_patch = variant("site_patch", {{0x4FE053u, static_cast<u8>(~byte_at(0x4FE053u))}});
    check(site_patch.readable && site_patch.differences.size() == 1 &&
              site_patch.differences[0].find("level-load at rva 0x4FE050 byte +3") != std::string::npos &&
              site_patch.differences[0].find("custom maps will not load") != std::string::npos,
          "game version: a copy with a hook-site byte changed fails, naming that one site and what it breaks");

    std::vector<std::pair<u32, u8>> offline;
    for (const loader::HookSite& s : loader::kHookSites) {
        for (std::size_t i = 0; s.has_patched && i < s.len; ++i) offline.push_back({static_cast<u32>(s.rva + i), s.patched[i]});
    }
    check(offline.size() == 18 && variant("rlay_offline", offline).ok(),
          "game version: rlay's -offline bytes at its four sites pass (the loader accepts them too)");

    const dist::GameVersionCheck limits = variant("limits_patch", {{0x16CA15Au, u8{0x40}}});
    check(limits.differences.size() == 1 && limits.differences[0].find("thread-memory-size") != std::string::npos &&
              limits.differences[0].find("stock limits") != std::string::npos,
          "game version: a changed engine-limits value is named with what it breaks");

    std::vector<u8> header = image;
    u32 lfanew = 0;
    std::memcpy(&lfanew, header.data() + 0x3C, sizeof lfanew);
    const std::size_t stamp_at = std::size_t{lfanew} + 8;   // IMAGE_FILE_HEADER.TimeDateStamp
    header[stamp_at] ^= 1;
    const fs::path stamp_path = dir / "timestamp_patch.exe";
    std::ofstream(stamp_path, std::ios::binary).write(reinterpret_cast<const char*>(header.data()), static_cast<std::streamsize>(header.size()));
    const dist::GameVersionCheck stamp = dist::check_game_version(stamp_path);
    fs::remove(stamp_path, ec);
    check(stamp.differences.size() == 1 && stamp.differences[0].find("PE build timestamp") != std::string::npos,
          "game version: another PE timestamp is named (-testmap requires it)");
}

}  // namespace

// From here on the whole process is a test copy: only a game inside `scratch`/copy may be used.
void test_copy_game_folders(const fs::path& scratch) {
    const fs::path copy = scratch / "copy", inside = copy / "game", outside = scratch / "outside" / "game", linked = copy / "linked", linked_bin = copy / "linked_bin";
    for (const fs::path& game : {inside, outside}) {
        fs::create_directories(dist::game_exe(game).parent_path());
        write_text(dist::game_exe(game), "a game");
    }
    fs::create_directories(linked_bin);
    const auto junction = [](const fs::path& link, const fs::path& target) {
        return _wsystem((L"mklink /J \"" + link.wstring() + L"\" \"" + target.wstring() + L"\" >nul").c_str()) == 0;
    };
    check(junction(linked, outside) && junction(linked_bin / "bin", outside / "bin"), "test copy: two links lead to the game outside");
    dist::mark_test_copy(copy);
    const auto taken = [](const fs::path& game) {
        const GameSearchPlaces places = game_search_places(game);
        check(places.oculus_libraries.empty() && places.default_libraries.empty(), "test copy: the installed game is never looked for");
        const Result<fs::path> accepted = accept_picked_game_folder(game);
        check(accepted.has_value() || has_code(accepted.diagnostics(), "TEST_COPY"), "test copy: a refusal says why");
        check(accepted.has_value() == !places.saved.empty(), "test copy: the picked and the saved folder follow the same rule");
        return accepted.has_value();
    };
    check(taken(inside), "test copy: a game inside it is taken");
    check(!taken(outside), "test copy: a game outside is refused");
    check(!taken(linked), "test copy: a link to a game outside is refused");
    check(!taken(linked_bin), "test copy: a game folder whose bin is a link to outside is refused");
    check(!taken(copy / ".." / "outside" / "game"), "test copy: outside by way of .. is refused");
    fs::remove(linked);
    fs::remove(linked_bin / "bin");
}

int main(int argc, char** argv) {
    HeadlessOptions options;
    fs::path        scratch;
    bool            only_stage = false;   // --only-stage 1: stop after the stage-only Play; no dummy game starts
    // --mutant play-running-refuses: a second Play refuses again (must-fail)
    // --mutant identity-check-off: every process reads as the one Play started (must-fail)
    // --mutant copy-takes-replace-level: a family copy emits under the pack's replace level (must-fail)
    // --mutant key-omits-runtime: the play key leaves the Quest runtime out (must-fail)
    // --mutant quest-name-of-unset: Quest report entries get no names, so they show hex ids (must-fail)
    std::string     mutant;
    if (argc == 3 && std::string_view(argv[1]) == "--only-test-copy") {
        const fs::path own = fs::absolute(argv[2]).lexically_normal() / "play_job_test_copy";
        if (!echo::test::claim_scratch(own)) return 2;
        test_copy_game_folders(own);
        std::cout << (g_failures == 0 ? "PLAY_JOB PASS" : "PLAY_JOB FAIL") << ", " << g_failures << " failed\n";
        return g_failures == 0 ? 0 : 1;
    }
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string flag = argv[i];
        const fs::path    value = argv[i + 1];
        if (flag == "--corpus") options.corpus = value;
        else if (flag == "--level") options.level = value.string();
        else if (flag == "--scratch") scratch = value;
        else if (flag == "--names") options.symbol_pool = value;
        else if (flag == "--roster") options.roster = value;
        else if (flag == "--levels") options.level_names = value;
        else if (flag == "--only-stage") only_stage = value == "1";
        else if (flag == "--mutant") mutant = value.string();
    }
    // The same defaults as --selftest: run from the repository root.
    if (options.symbol_pool.empty()) options.symbol_pool = "recon/name_recovery/symbol_pool.txt";
    if (options.roster.empty()) options.roster = "registry/level_roster.tsv";
    if (options.level_names.empty()) options.level_names = "recon/name_recovery/level_names.json";
    if (options.corpus.empty() || scratch.empty()) {
        std::cerr << "usage: play_job_tests --corpus <dir> --level <stem> --scratch <dir>\n";
        return 2;
    }
    check(kill_children_on_exit(), "every dummy game is killed when this test exits, whatever the path");
    if (mutant == "identity-check-off") dist::set_identity_check_off_for_test(true);

    // ── the player's launch arguments ──
    {
        const Result<std::vector<std::string>> parsed = echo::dist::parse_launch_arguments(R"(  -noovr  -mp "<ECHO_ROOT> Data\x" -a"b c"d "" )");
        check(parsed.has_value() && parsed.value() == std::vector<std::string>{"-noovr", "-mp", "<ECHO_ROOT> Data\\x", "-ab cd", ""},
              "launch arguments split on spaces, with double quotes grouping and an empty \"\" kept");
        check(!echo::dist::parse_launch_arguments("-a \"open").has_value() && !echo::dist::parse_launch_arguments("-a\n-b").has_value(),
              "an unclosed quote and a line break are refused");
        std::vector<std::string> sent{"-noovr", "-loginhost", "ws://somebody.example/login", "-NOOVR2", "-windowed", ""};
        const std::vector<std::string> taken = echo::dist::take_out_unsafe_map_options(sent);
        check(sent == std::vector<std::string>{"-noovr", "-windowed"} &&
                  taken == std::vector<std::string>{"-loginhost", "ws://somebody.example/login", "-NOOVR2", ""},
              "a map file brings only harmless start options along");
        std::vector<std::string>       of_pc{"-foo", "1", "-noovr"};
        const std::vector<std::string> not_used = echo::dist::add_map_options(of_pc, {"-noovr", "-foo", "1", "-loginhost", "ws://x", "-capturevp2", "-capturevp2"});
        check(of_pc == std::vector<std::string>{"-foo", "1", "-noovr", "-capturevp2"} && not_used == std::vector<std::string>{"-loginhost", "ws://x"},
              "this PC's start options always count; the map adds only its allowed ones, none twice, and an option this PC has isn't called left out");
        echo::dist::LaunchRequest twice{"X:\\game", "mpl_arena_a", "echo_arena"};
        twice.user_args = {"-windowed", "-noovr"};
        const std::wstring once = echo::dist::launch_arguments(twice);
        check(once.find(L"-windowed") == once.rfind(L"-windowed") && once.ends_with(L" -noovr"), "an option the editor passes itself isn't passed twice");
        echo::dist::LaunchRequest request{"X:\\game", "mpl_arena_a", "echo_arena"};
        request.user_args = {"-noovr", "<ECHO_ROOT> Data\\", "say \"hi\"", ""};
        const std::wstring line = echo::dist::launch_arguments(request);
        check(line.ends_with(LR"( -noovr "<ECHO_ROOT> Data\\" "say \"hi\"" "")"),
              "user arguments follow the editor's, each quoted the way CommandLineToArgvW reads it back");
        int     argc_back = 0;
        LPWSTR* argv_back = CommandLineToArgvW((L"echovr.exe " + line).c_str(), &argc_back);
        check(argv_back != nullptr && argc_back >= 4 && std::wstring(argv_back[argc_back - 3]) == L"<ECHO_ROOT> Data\\" &&
                  std::wstring(argv_back[argc_back - 2]) == L"say \"hi\"" && std::wstring(argv_back[argc_back - 1]).empty(),
              "CommandLineToArgvW reads each user argument back unchanged");
        LocalFree(argv_back);
    }

    // ── QUEST-PARITY §3.3, §3.10: only the main map takes the pack's replace level; the Quest runtime keys a Play ──
    {
        if (mutant == "copy-takes-replace-level" || mutant == "key-omits-runtime") perf::set_mutants(mutant);
        const auto with_pack = [](bool pack) {
            JobRequest r;
            r.quest_headset_test_pack = pack;
            r.quest_replace_level = "mpl_lobby_b2";
            return r;
        };
        check(quest_level_name(with_pack(true), QuestLevelRole::FamilyCopy, "copy_a") == "copy_a",
              "Q6: a family copy keeps its own Quest level under the headset pack");
        check(quest_level_name(with_pack(true), QuestLevelRole::Main, "my_map") == "mpl_lobby_b2",
              "Q6: under the headset pack the main map takes the level it replaces");
        check(quest_level_name(with_pack(false), QuestLevelRole::Main, "my_map") == "my_map",
              "Q6: without the headset pack the main map keeps its own Quest level");
        JobRequest stock, nevr;
        nevr.quest_runtime = persist::QuestRuntime::Nevr;
        check(play_request_key(stock) != play_request_key(nevr), "Q6: requests differing only in the Quest runtime have different play keys");
        perf::set_mutants("");
    }

    // ── T16: nEVR's launch profile. -testmap is gone; a test launch is ECHOMAPS_TESTMAP=1; a hold adds -no-update ──
    {
        const auto nevr_profile = [](std::wstring_view args) {
            return args.find(L"-testmap") == std::wstring_view::npos && args.starts_with(L"-region usc -offline -windowed -level ");
        };
        echo::dist::LaunchRequest test{"X:\\game", "mpl_arena_a", "echo_arena"};
        check(nevr_profile(echo::dist::launch_arguments(test)), "T16: a test launch is nEVR's -offline -windowed profile, never -testmap");
        check(!nevr_profile(L"-testmap -windowed -level mpl_arena_a -region usc -gametype echo_arena -loginhost 127.0.0.1"),
              "T16 must-fail: 0.1.12's -testmap argument string fails the same check");
        const std::pair<std::wstring, std::wstring> testmap_env{L"ECHOMAPS_TESTMAP", L"1"};
        const auto env = echo::dist::launch_environment(test);
        check(std::count(env.begin(), env.end(), testmap_env) == 1, "T16: a test launch sets ECHOMAPS_TESTMAP=1");
        check(echo::dist::launch_arguments(test).find(L"-no-update") == std::wstring::npos, "T16: no hold, no -no-update");
        test.no_update = true;
        check(echo::dist::launch_arguments(test).find(L" -no-update") != std::wstring::npos, "T16: an update hold adds -no-update");
        test.testmap = false;
        check(echo::dist::launch_environment(test).empty(), "T16: a launch that is not a test leaves ECHOMAPS_TESTMAP unset");
    }

    // ── a copy's gametype comes from its source level's family ──
    {
        const echo::model::Document none;
        check(echo::ui::default_gametype(none, "mpl_arena_a", "r14_glb_global_mp") == "echo_arena", "an arena copy lists echo_arena");
        check(echo::ui::default_gametype(none, "mpl_combat_dyson", "mpl_combat_war_room") == "echo_combat", "a combat copy lists echo_combat");
        check(echo::ui::default_gametype(none, "mpl_lobby_b2", "r14_glb_global_mp") == "Social_2.0", "a lobby copy lists Social_2.0");
        check(echo::ui::default_gametype(none, "my_map", "") == "Social_2.0", "a level of no stock family with no goals is social");
        echo::model::Document chosen;
        chosen.level.mode = echo::model::StoredMode::Combat;
        check(echo::ui::default_gametype(chosen, "mpl_arena_a", "r14_glb_global_mp") == "echo_combat", "the project's chosen mode wins");
        chosen.level.gametype = "echo_combat_private";
        check(echo::ui::default_gametype(chosen, "mpl_arena_a", "r14_glb_global_mp") == "echo_combat_private", "a stored gametype wins");
    }
    std::error_code ec;
    if (!echo::test::claim_scratch(scratch, {options.corpus})) return 2;

    // ── No real paths: nEVR's root and the loader root resolve under scratch from here on ──
    wchar_t real_local[MAX_PATH * 2] = {};
    GetEnvironmentVariableW(L"LOCALAPPDATA", real_local, static_cast<DWORD>(std::size(real_local)));
    const fs::path fake_local = scratch / "localappdata";
    fs::create_directories(fake_local, ec);
    SetEnvironmentVariableW(L"LOCALAPPDATA", fake_local.c_str());
    SetEnvironmentVariableW(L"ECHOMAPS_ROOT", nullptr);
    {
        const auto under = [](const fs::path& path, const fs::path& root) {
            const std::wstring p = path.lexically_normal().wstring(), r = root.lexically_normal().wstring();
            return !r.empty() && p.size() > r.size() && _wcsnicmp(p.c_str(), r.c_str(), r.size()) == 0 && (p[r.size()] == L'\\' || p[r.size()] == L'/');
        };
        const echo::Result<fs::path> lroot = dist::default_loader_root();
        check(lroot.has_value() && lroot.value() == fake_local / "nevr" / "echovr" / "echomaps" && under(lroot.value(), fake_local),
              "T16: the loader root is <LOCALAPPDATA>\\nevr\\echovr\\echomaps, here under scratch");
        check(lroot.has_value() && !under(lroot.value(), fake_local / "nevr" / "echovr" / "content"),
              "T16: the loader root is outside nevr's content folder (nevr reads every folder there as a content pack)");
        check(lroot.has_value() && !under(lroot.value(), fs::path(real_local)),
              "no real paths, must-fail: the same comparison against the real LOCALAPPDATA is false");
        check(dist::maps_folder(scratch / "any_install") == scratch / "any_install" / "bin" / "win10" / "plugins" / "echomaps" / "maps",
              "maps_folder() is EVR-Runtime's, in the game folder");
    }
    const fs::path nevr_root = fake_local / "nevr" / "echovr";

    // ── install checks: nEVR's four parts ──
    const fs::path bundled_loader = exe_dir() / "EchoMapLoader.dll";
    const fs::path fake_host = exe_dir() / "play_fake_nevr_host.dll";
    const fs::path empty_install = scratch / "empty_install";
    fs::create_directories(empty_install);
    const std::vector<PartCheck> missing = check_install(empty_install);
    check(missing.size() == 2 && std::none_of(missing.begin(), missing.end(), [](const PartCheck& p) { return p.ok || p.problem.empty(); }) &&
              missing[1].problem.find("Settings") != std::string::npos,
          "check_install: an empty folder reports Echo VR and EVR-Runtime missing, each with a sentence that names Settings");
    for (const PartCheck& p : missing) std::cout << "     " << p.name << ": " << p.problem << "\n";
    check(fs::exists(bundled_loader) && fs::exists(fake_host), "the built EchoMapLoader.dll and the fake nEVR host are beside the tests");

    const fs::path install = scratch / "fake_install";
    const fs::path bin = install / "bin" / "win10";
    fs::create_directories(bin);
    fs::create_directories(nevr_root / "plugins");
    fs::copy_file(exe_dir() / "echo_play.exe", bin / "echovr.exe", fs::copy_options::overwrite_existing, ec);
    const fs::path nevr_install = scratch / "fake_nevr_install";
    fs::create_directories(nevr_install / "bin" / "win10");
    fs::copy_file(exe_dir() / "echo_play.exe", nevr_install / "bin" / "win10" / "echovr.exe", fs::copy_options::overwrite_existing, ec);
    fs::copy_file(fake_host, nevr_install / "bin" / "win10" / "BugSplat64.dll", fs::copy_options::overwrite_existing, ec);
    fs::copy_file(fake_host, nevr_root / "nevr-runtime.dll", fs::copy_options::overwrite_existing, ec);
    {
        dist::PreflightOptions options_t16;
        options_t16.check_game_version = false;
        options_t16.running_check_scope = install;
        const Status no_plugin = dist::preflight(nevr_install, options_t16);
        check(has_code(no_plugin.diagnostics(), "PLAY.NO_PLUGIN") && has_code(no_plugin.diagnostics(), "PLAY.NO_PLUGIN_ENTRY") &&
                  !has_code(no_plugin.diagnostics(), "PLAY.NO_NEVR"),
              "T16 must-fail: a preflight on a fake nEVR install without the plugin refuses NO_PLUGIN and NO_PLUGIN_ENTRY (saw " +
                  codes_of(no_plugin.diagnostics()) + ")");
        options_t16.nevr_root = scratch / "empty_nevr";
        const Status no_nevr = dist::preflight(empty_install, options_t16);
        check(has_code(no_nevr.diagnostics(), "PLAY.NO_NEVR"), "T16: no nEVR host refuses NO_NEVR (saw " + codes_of(no_nevr.diagnostics()) + ")");
        check(!dist::has_managed_plugin_entry("plugins:\n  - name: EchoMapLoader\n    enabled: true\n") &&
                  !dist::has_managed_plugin_entry("  # >>> EchoConstruct: EchoMapLoader\n  - name: EchoMapLoader\n    enabled: false\n"
                                                  "  # <<< EchoConstruct: EchoMapLoader\n"),
              "T16: an entry outside the editor's block, or a disabled one, is not the managed plugin entry");
    }
    fs::copy_file(bundled_loader, nevr_root / "plugins" / "EchoMapLoader.dll", fs::copy_options::overwrite_existing, ec);
    write_text(nevr_root / "config.yaml",
               "version: 1\r\nplugins:\r\n  # >>> EchoConstruct: EchoMapLoader (managed by the editor; edits inside this block are replaced)\r\n"
               "  - name: EchoMapLoader\r\n    file: EchoMapLoader.dll\r\n    enabled: true\r\n    early: true\r\n"
               "  # <<< EchoConstruct: EchoMapLoader\r\n");
    // Play's export classifies every row against the game's stock index (D2c), read from the install:
    // the dummy install carries a stand-in main manifest with no stock rows, so every row is an ADD.
    const echo::Result<dist::StockIndex> stand_in = echo::testing::fixture_stock_index(scratch / "stock_fixture");
    fs::copy(scratch / "stock_fixture" / "install" / "_data", install / "_data", fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    check(stand_in.has_value() && !ec, "the fake install carries a stand-in game data manifest");
    check(check_install(nevr_install)[1].problem.find("nEVR") != std::string::npos, "check_install: a game with nEVR says so");
    // The map of this test has scripts, which an older map loader refuses.
    wchar_t own_exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, own_exe, MAX_PATH);
    std::ifstream our_loader(fs::path(own_exe).parent_path() / "EvrMapLoader.dll", std::ios::binary);
    evr_fixture::map_loader_bytes.assign(std::istreambuf_iterator<char>(our_loader), {});
    evr::Seams runtime = evr_fixture::put_runtime(bin);
    runtime.work_dir = scratch / "evr_work";
    runtime.game_running = [&bin] { return live_process(bin / "echovr.exe").has_value(); };
    const fs::path test_start_dll = scratch / "editor" / evr::kTestStartDll;
    write_text(test_start_dll, "MZ made-up test start");
    write_text(bin / "plugins" / "config.json", "{\"maps\": true}");
    const std::vector<PartCheck> ready = check_install(install, runtime);
    check(std::all_of(ready.begin(), ready.end(), [](const PartCheck& p) { return p.ok; }), "check_install: the fake install is complete");
    // From here on it is an own build the user accepted: a map with scripts has to go through Play with it too.
    fs::remove(evr_fixture::version_dir(bin, evr_fixture::Options{}.version) / evr_fixture::kManifestFile);
    const PartCheck own_build = check_install(install, runtime)[1];
    check(!own_build.ok && !own_build.own_build.empty(), "check_install: an own build waits for the user's yes");
    runtime.accepted_build = [accepted = own_build.own_build] { return accepted; };
    check(check_install(install, runtime)[1].ok, "check_install: an accepted own build is ready");
    check(!runtime_need(install, true, runtime), "an accepted own build with our map loader plays a map with scripts");
    {   // the same version number everywhere: only what the loader reports counts
        const evr::Installed accepted = evr::inspect(bin, false, runtime);
        evr::Installed       official = accepted;
        official.own_build.clear();
        const auto own_old = runtime_need(accepted, true, true), old = runtime_need(official, true, true);
        const auto none = runtime_need(evr::Installed{}, false, true);
        check(!runtime_need(official, true, false) && !runtime_need(accepted, true, false), "a map without scripts plays with an older loader");
        check(own_old && old && none && own_old->can_install && own_old->own_build.empty() && old->can_install && none->can_install &&
                  own_old->text != old->text && old->text != none->text && own_old->text != none->text,
              "a map with scripts: an old own build, an old release and no EVR-Runtime each have their own sentence and the installer");
    }

    // ── An echovr.exe that differs at the loader's sites (the dummy) is a question before Play, not a refusal ──
    {
        const auto refuses_version = [&](bool check_game_version) {
            dist::PreflightOptions options;
            options.check_game_version = check_game_version;
            options.running_check_scope = install;
            const Status status = dist::preflight(install, options);
            return std::any_of(status.diagnostics().begin(), status.diagnostics().end(),
                               [](const Diagnostic& d) { return d.code == "PLAY.GAME_VERSION"; });
        };
        check(dist::check_game_version(dist::game_exe(install)).readable && !game_version_question(install, true).empty(),
              "game version: the dummy echovr.exe reads as a PE and differs at the loader's sites, so Play asks first");
        check(game_version_question(install, false).empty(), "game version: \"Don't check the game version\" skips the question");
        check(game_version_question(scratch / "no_such_install", true).empty(),
              "game version: a missing echovr.exe is not asked about (preflight refuses it as NO_GAME)");
        check(!refuses_version(false), "game version: Launch anyway runs preflight without the version refusal");
        check(refuses_version(true), "game version: preflight's own check still refuses an untested build when it is on");
    }
    test_game_version_on_copies(scratch);
    SetEnvironmentVariableW(L"ECHO_PLAY_DUMMY", L"1");

    // ── GAME_RUNNING scope: a test-mode preflight must ignore ANOTHER run's dummy game (so two
    //    agents' own suites do not refuse each other); a real Play's preflight (no scope) must
    //    keep refusing while ANY echovr.exe runs, whoever started it. ──
    {
        const fs::path install2 = scratch / "fake_install_scope";
        const fs::path bin2 = install2 / "bin" / "win10";
        fs::create_directories(bin2 / "plugins");
        fs::copy_file(exe_dir() / "echo_play.exe", bin2 / "echovr.exe", fs::copy_options::overwrite_existing, ec);
        fs::copy_file(fake_host, bin2 / "BugSplat64.dll", fs::copy_options::overwrite_existing, ec);

        const fs::path exe2 = bin2 / "echovr.exe";
        std::wstring   command_line = L"\"" + exe2.wstring() + L"\" -level dummy_hang";
        STARTUPINFOW         startup{sizeof startup};
        PROCESS_INFORMATION  info{};
        const BOOL started = CreateProcessW(exe2.c_str(), command_line.data(), nullptr, nullptr, FALSE, 0, nullptr,
                                            bin2.c_str(), &startup, &info);
        check(started == TRUE, "GAME_RUNNING scope: the second install's dummy game started");
        if (started) CloseHandle(info.hThread);

        std::optional<std::vector<DWORD>> seen;
        for (int i = 0; i < 100 && !(seen && !seen->empty()); ++i) {
            seen = processes_running(exe2);
            if (!seen || seen->empty()) Sleep(50);
        }
        check(seen.has_value() && !seen->empty(), "GAME_RUNNING scope: the second install's dummy is running");

        const auto has_code = [](const Status& s, const char* code) {
            return std::any_of(s.diagnostics().begin(), s.diagnostics().end(),
                               [&](const Diagnostic& d) { return d.code == code; });
        };

        dist::PreflightOptions scoped_to_1;
        scoped_to_1.check_game_version = false;
        scoped_to_1.running_check_scope = install;   // NOT install2, where the dummy actually runs
        check(!has_code(dist::preflight(install, scoped_to_1), "PLAY.GAME_RUNNING"),
              "test-mode preflight scoped to install A ignores install B's dummy game");

        dist::PreflightOptions unscoped;
        unscoped.check_game_version = false;
        check(has_code(dist::preflight(install, unscoped), "PLAY.GAME_RUNNING"),
              "product-mode preflight (no scope) still refuses while ANY echovr.exe runs, anywhere");

        dist::PreflightOptions scoped_to_2;
        scoped_to_2.check_game_version = false;
        scoped_to_2.running_check_scope = install2;
        check(has_code(dist::preflight(install2, scoped_to_2), "PLAY.GAME_RUNNING"),
              "test-mode preflight scoped to install B still catches install B's OWN dummy game");

        if (info.hProcess) {
            TerminateProcess(info.hProcess, 1);
            WaitForSingleObject(info.hProcess, 10000);
            CloseHandle(info.hProcess);
        }
    }

    if (const std::optional<fs::path> found = detect_game_install()) std::cout << "     detected Echo VR at " << found->string() << "\n";
    else std::cout << "     no Echo VR install detected on this PC\n";

    // ── open the level ──
    EditorController c;
    for (const char* name : {"MyMap", "2nd_map", "_map"}) {
        JobRequest misnamed;
        misnamed.export_options.map_name = name;
        Status refused_name;
        check(start_play_job(c, misnamed, std::make_shared<PlayMonitor>(), refused_name) == nullptr && has_code(refused_name.diagnostics(), "PLAY.MAP_NAME"),
              std::string(name) + " is refused before lighting and build");
    }
    load_headless_sources(c.session(), options);
    const Status opened = c.open_stock_level(options.corpus, options.level);
    check(c.session().is_open(), "opened " + options.level);
    if (!c.session().is_open()) {
        for (const Diagnostic& d : opened.diagnostics()) std::cout << "     " << d.code << ": " << d.message << "\n";
        return 1;
    }
    // Product law: a Quest report entry names its row as the editor does, never by hex id.
    {
        if (mutant == "quest-name-of-unset") perf::set_mutants(mutant);
        // Stock actors carry no name string; an object the user added is named under the map, as a copy would be.
        model::Document doc = c.document();
        const model::Actor* named = nullptr;
        if (!doc.actors.empty()) {
            doc.actors.front().name = "qjob/prop_copy";
            named = &doc.actors.front();
        }
        const std::string copy_level = "qjob_family_copy";
        const std::string known[] = {copy_level};
        const std::function<std::string(u64)> name_of = quest_row_names(c.session().names(), doc, known);
        const auto shown = [&](const std::string& name) {
            const u64 hash = static_cast<u64>(rad_hash(name));
            const std::string found = name_of ? name_of(hash) : std::string();
            char hex[17];
            std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(hash));
            return found.empty() ? std::string(hex) : found;
        };
        check(shown(options.level) == options.level, "Q6: a Quest report entry names the stock level " + options.level + " (shows " + shown(options.level) + ")");
        check(shown(copy_level) == copy_level, "Q6: a Quest report entry names the export's family copy " + copy_level + " (shows " + shown(copy_level) + ")");
        check(named != nullptr && shown(named->name) == named->name,
              "Q6: a Quest report entry names the map's actor " + (named ? named->name + " (shows " + shown(named->name) + ")" : std::string("(none found)")));
        perf::set_mutants("");
    }

    const auto monitor = std::make_shared<PlayMonitor>();
    const fs::path maps_root = scratch / "EchoMaps";
    const fs::path test_maps = maps_root / "maps";
    const auto     in_test_maps = [&](const std::string&) { return test_maps / "a0_ec_play_0.kfclvl"; };
    const auto request_for = [&](std::string name) {
        JobRequest r;
        r.kind = JobKind::Play;
        r.export_options.map_name = std::move(name);
        r.author = "play_job_tests";
        r.install_root = install;
        r.maps_root = maps_root;
        r.preflight.check_game_version = false;   // the dummy is not the pinned echovr.exe
        r.preflight.running_check_scope = install;   // ignore another run's dummy, not this run's own
        r.runtime_parts = runtime;
        r.test_start_dll = test_start_dll;
        return r;
    };

    // ── Stage only: export and install exactly as Play does, then stop before starting the game ──
    {
        const std::string name = "emk2_stage_" + options.level;
        JobRequest        request = request_for(name);
        request.stage_only = true;
        PlayJob job(snapshot_for_export(c.session()), request, monitor);
        Run     run;
        pump_to_end(job, run);
        for (const Issue& i : run.all.issues) std::cout << "     " << i.code << ": " << i.message << "\n";
        const std::optional<StagedLaunch> staged = job.staged();
        check(job.stage() == JobStage::Finished && staged.has_value(), "stage only: Play finishes with a staged launch");
        const std::optional<fs::path> output = job.output();
        const fs::path installed = in_test_maps(name);
        check(staged && output && staged->installed == installed && is_play_copy_of(installed, *output),
              "stage only: the export is installed in the test folder under the test's own name");
        dist::LaunchRequest expected{install, name, "Social_2.0"};
        expected.maps_root = maps_root;
        expected.player_sign_in = true;
        const bool env_ok = staged && staged->environment == dist::launch_environment(expected) &&
                            std::any_of(staged->environment.begin(), staged->environment.end(),
                                        [&](const auto& v) { return v.first == L"ECHOMAPS_ROOT" && fs::path(v.second) == maps_root; });
        check(staged && staged->exe == dist::game_exe(install) && staged->arguments == dist::launch_arguments(expected) && env_ok,
              "stage only: the exe, arguments and environment are exactly what Play passes to the game");
        const std::string line = staged ? staged_command_line(*staged) : std::string();
        std::cout << "     " << line << "\n";
        check(line.find("-region usc -offline -windowed -level " + name + " -gametype Social_2.0") != std::string::npos &&
                  line.find("ECHOMAPS_TESTMAP=1 ") != std::string::npos && line.find("-testmap") == std::string::npos &&
                  run.has_line("editor", "Prepared only; the game was not started"),
              "stage only: the console shows the exact launch command, ECHOMAPS_TESTMAP=1 and no -testmap");
        const std::optional<std::vector<DWORD>> seen = processes_running(bin / "echovr.exe");
        check(!job.timings().launched && seen && seen->empty(), "stage only: no game process was started");
    }
    if (only_stage) {
        std::cout << (g_failures == 0 ? "PLAY JOB PASS" : "PLAY JOB FAIL") << " (stage only), " << g_failures << " failures\n";
        return g_failures == 0 ? 0 : 1;
    }

    // ── B8: Play click -> process started, on the reference level ──
    {
        const std::string name = "emk2_b8_" + options.level;
        JobRequest        request = request_for(name);
        request.clicked = std::chrono::steady_clock::now();
        const auto snapshot_started = std::chrono::steady_clock::now();
        ExportSnapshot snapshot = snapshot_for_export(c.session());
        const double   snapshot_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - snapshot_started).count();
        PlayJob job(std::move(snapshot), request, monitor);
        Run     run;
        pump(job, run, [&] { return job.stage() == JobStage::InGame; });
        for (const Issue& i : run.all.issues) std::cout << "     " << i.code << ": " << i.message << "\n";
        const JobTimings t = job.timings();
        check(job.stage() == JobStage::InGame, "Play reached In game (dummy game)");
        if (job.stage() == JobStage::InGame) {
            const std::optional<std::vector<DWORD>> seen = processes_running(bin / "echovr.exe");
            check(seen && !seen->empty(), "CONTROL the process scan sees the running dummy");
        }
        check(t.exported && t.installed && t.launched && t.map_loaded && t.in_game, "every progress step reported a time");
        if (t.launched) {
            std::cout << "BENCH B8 single_sample=" << static_cast<int>(*t.launched) << " counters=snapshot_ms=" << static_cast<int>(snapshot_ms)
                      << ",export_ms=" << static_cast<int>(t.exported.value_or(0))
                      << ",install_ms=" << static_cast<int>(t.installed.value_or(0) - t.exported.value_or(0))
                      << ",launch_ms=" << static_cast<int>(*t.launched - t.installed.value_or(0)) << ",level=" << options.level
                      << ",game=dummy\n";
            // A measurement only: other tests run beside this one, so a time limit would fail on a busy PC.
            std::cout << "BENCH B8 goal 15000 ms on an idle PC\n";
        }
        const std::string cl = run.command_line();
        std::cout << "     " << cl << "\n";
        check(cl.find("-region usc -offline -windowed -level " + name + " -gametype Social_2.0") !=
                      std::string::npos &&
                  cl.find("127.0.0.1") == std::string::npos && cl.find("-kfclvl") == std::string::npos && cl.find("-testmap") == std::string::npos,
              "an add map launches offline with its own -level and Social_2.0, and signs in with the player's own account");
        check(run.has_line("loader", "The game starts offline."), "the game found our test start, the dev setting and ECHOMAPS_TESTMAP");
        check(monitor->running() && !monitor->network_guarded(), "the editor's Play runs without the network guard (A17)");
        check(run.has_line("loader", "MERGED") && run.has_line("game", "Map loaded.") && run.has_line("game", "In game."),
              "Console lines are tagged loader/game and carry the plain markers");
        const std::optional<fs::path> output = job.output();
        check(output && is_play_copy_of(in_test_maps(name), *output), "the installed map is the exported one under the test's own name");

        // The player's own game, started outside the editor: the same dummy echovr.exe, from the scope
        // test's install, which this run's scoped preflight ignores.
        const fs::path      outside_exe = scratch / "fake_install_scope" / "bin" / "win10" / "echovr.exe";
        std::wstring        outside_line = L"\"" + outside_exe.wstring() + L"\" -level dummy_hang";
        STARTUPINFOW        outside_startup{sizeof outside_startup};
        PROCESS_INFORMATION outside{};
        const bool outside_started = CreateProcessW(outside_exe.c_str(), outside_line.data(), nullptr, nullptr, FALSE, 0, nullptr,
                                                    outside_exe.parent_path().c_str(), &outside_startup, &outside) == TRUE;
        check(outside_started, "owner-safety CONTROL: a game started outside the editor is running");
        if (outside_started) CloseHandle(outside.hThread);
        const auto outside_alive = [&] { return outside_started && WaitForSingleObject(outside.hProcess, 0) == WAIT_TIMEOUT; };

        JobRequest second_request = request_for("emk2_second");
        second_request.replace_running_game = mutant != "play-running-refuses";
        PlayJob second(snapshot_for_export(c.session()), std::move(second_request), monitor);
        Run     second_run;
        pump(second, second_run, [&] { return second.stage() == JobStage::InGame; });
        check(second.stage() == JobStage::InGame && second_run.has_issue("PLAY.RESTARTED") && !second_run.has_issue("PLAY.RUNNING"),
              "heal.PLAY.RUNNING: a second Play while the game runs closes it and plays the new export");
        check(monitor->running(), "the second Play's game is the one running");
        check(outside_alive(), "owner-safety: the second Play left the game started outside the editor running");

        std::optional<dist::ProcessIdentity> editors;
        if (const std::optional<std::vector<DWORD>> pids = processes_running(bin / "echovr.exe")) {
            for (const DWORD pid : *pids) {
                HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
                if (process == nullptr) continue;
                DWORD code = 0;
                if (GetExitCodeProcess(process, &code) && code == STILL_ACTIVE) editors = dist::identify_process(process);
                CloseHandle(process);
            }
        }
        const std::optional<dist::ProcessIdentity> outsiders = outside_started ? dist::identify_process(outside.hProcess) : std::nullopt;
        check(editors && outsiders && dist::is_same_process(*outsiders, outside.hProcess),
              "owner-safety CONTROL: both games are identified, and a process reads as itself");
        if (editors && outsiders) {
            check(!dist::is_same_process(*editors, outside.hProcess),
                  "owner-safety: the player's own game never reads as the editor's game, though both are an echovr.exe");
            dist::ProcessIdentity reused = *outsiders;
            reused.created -= 1;
            check(!dist::is_same_process(reused, outside.hProcess), "owner-safety: the same pid with another start time is another process");
            dist::ProcessIdentity moved = *outsiders;
            moved.image = editors->image;
            check(!dist::is_same_process(moved, outside.hProcess), "owner-safety: the same pid and start time from another exe is another process");
            check(!dist::is_same_process(dist::ProcessIdentity{}, outside.hProcess), "owner-safety: an empty record is no process");
        }

        job.cancel();
        pump_to_end(job, run);
        check(job.stage() == JobStage::Cancelled && !monitor->running(), "Stop closes the game");
        check(outside_alive(), "owner-safety: Stop left the game started outside the editor running");
        if (outside_started) {
            TerminateProcess(outside.hProcess, 1);
            WaitForSingleObject(outside.hProcess, 10000);
            CloseHandle(outside.hProcess);
        }
    }

    // ── Cancel before the game starts ──
    {
        PlayJob job(snapshot_for_export(c.session()), request_for("emk2_cancelled"), monitor);
        job.cancel();
        Run run;
        pump_to_end(job, run);
        check(job.stage() == JobStage::Cancelled && !job.timings().launched && !monitor->running() &&
                  !fs::exists(in_test_maps("emk2_cancelled")),
              "Cancel during export: nothing installed, nothing launched");
    }

    // ── A stock level under its own name is an override map: -level names it, nothing else ──
    {
        PlayJob job(snapshot_for_export(c.session()), request_for(options.level), monitor);
        Run     run;
        // The dummy would log ECHOMAPS_ACTIVE right after its command line, before the lobby line.
        pump(job, run, [&] { return run.has_line("game", "[NETLOBBY] Starting session"); });
        const std::string cl = run.command_line();
        check(cl.find("-testmap") == std::string::npos && cl.find("-level " + options.level + " ") != std::string::npos &&
                  cl.find("-kfclvl") == std::string::npos && !run.has_line("game", "ECHOMAPS_ACTIVE"),
              "an override map launches with its own -level, no -kfclvl and no ECHOMAPS_ACTIVE");
        job.cancel();
        pump_to_end(job, run);
        check(job.stage() == JobStage::Cancelled && !monitor->running(), "and Stop closes it");
    }

    // ── A game that closes before getting in game ──
    {
        PlayJob job(snapshot_for_export(c.session()), request_for("dummy_exit"), monitor);
        Run     run;
        pump_to_end(job, run);
        check(job.stage() == JobStage::Failed && run.has_issue("PLAY.EXITED"), "a game that exits early fails with PLAY.EXITED");
    }

    // ── In the game's own maps folder: whatever ends the test, plugins\\ is as before ──
    {
        const fs::path plugins = bin / "plugins", game_maps = plugins / "echomaps" / "maps";
        write_text(game_maps / "mine.kfclvl", "the player's own map");
        write_text(game_maps / "a0_echoconstruct_play_mine.kfclvl", "the player's own map with a name like ours");
        const evr_fixture::Tree before = evr_fixture::tree_of(plugins);
        const auto as_before = [&] { return evr_fixture::tree_of(plugins) == before; };
        const auto play = [&](const std::string& name, auto&& change) {
            JobRequest r = request_for(name);
            r.maps_root.clear();
            change(r);
            return std::make_unique<PlayJob>(snapshot_for_export(c.session()), std::move(r), monitor);
        };
        const auto nothing = [](JobRequest&) {};
        for (const auto& [name, code] : {std::pair{"dummy_refused", "PLAY.OFFLINE_REFUSED"}, std::pair{"dummy_public", "PLAY.PUBLIC_SESSION"},
                                         std::pair{"dummy_unowned", "PLAY.NOT_OWNED"}, std::pair{"dummy_signin", "PLAY.SIGN_IN"},
                                         std::pair{"dummy_mapless", "PLAY.MAP_REFUSED"}}) {
            const auto job = play(name, [](JobRequest& r) { r.sign_in_wait = std::chrono::milliseconds(300); });
            Run        run;
            pump_to_end(*job, run);
            check(job->stage() == JobStage::Failed && run.has_issue(code) && !run.has_issue("PLAY.EXITED") && !monitor->running(),
                  std::string(name) + " ends the test with " + code + " and no second reason");
            check(as_before(), std::string(name) + ": plugins is as before");
            for (const std::string_view secret : {"hunter2", "game.example"})
                check(!run.has_line("game", secret), std::string(name) + ": the server address isn't shown");
        }
        {
            const auto job = play("dummy_hang", [](JobRequest& r) { r.quiet_wait = std::chrono::milliseconds(300); });
            Run        run;
            pump(*job, run, [&] { return run.has_issue("PLAY.QUIET"); });
            check(run.has_issue("PLAY.QUIET") && monitor->running() && !as_before(), "a silent game is mentioned, and goes on");
            job->cancel();
            pump_to_end(*job, run);
            check(job->stage() == JobStage::Cancelled && as_before(), "Stop puts plugins back");
        }
        {
            const auto job = play("emk2_no_plugin", [&](JobRequest& r) { r.test_start_dll = scratch / "no_such.dll"; });
            Run        run;
            pump_to_end(*job, run);
            check(job->stage() == JobStage::Failed && run.has_issue("PLAY.TEST_START") && !job->timings().launched && as_before(),
                  "without our plugin nothing starts and nothing stays");
        }
        {   // The editor is killed: the job is never polled again and never ends, as nothing in it runs any more.
            PlayJob* killed = play("emk2_killed_editor", nothing).release();
            Run      run;
            pump(*killed, run, [&] { return killed->stage() == JobStage::InGame; });
            check(killed->stage() == JobStage::InGame && !as_before(), "killed editor CONTROL: the game runs and the test is in it");
            check(evr::end_left_over_test_starts(runtime).reason == evr::Reason::GameRunning && !as_before(),
                  "killed editor: nothing is taken out while the game runs");
            if (const std::optional<DWORD> pid = live_process(bin / "echovr.exe")) kill_process(*pid);
            for (int i = 0; i < 100 && live_process(bin / "echovr.exe"); ++i) Sleep(50);

            const fs::path test_map = game_maps / "a0_ec_play_0.kfclvl";
            check(fs::exists(test_map), "killed editor CONTROL: the test map is still in the game");
            check(real_loader_takes(test_map, scratch / "loader"), "the installed map loader's own code takes the file that Play puts in");
            const std::optional<fs::path> exported = killed->output();
            check(exported && real_loader_takes(*exported, scratch / "loader"), "and the file that Export writes");
            const fs::path renamed = scratch / "renamed" / "my_friends_map.kfclvl";
            fs::create_directories(renamed.parent_path());
            if (exported) fs::copy_file(*exported, renamed, fs::copy_options::overwrite_existing, ec);
            check(!real_loader_takes(renamed, scratch / "loader"), "CONTROL: it refuses an export that was renamed");

            check(normal_start(bin) == 4 && !fs::exists(test_map), "killed editor: a normal start of the game takes the test map out and closes");
            check(evr_fixture::tree_of(game_maps).contains("mine.kfclvl") && evr_fixture::tree_of(game_maps).contains("a0_echoconstruct_play_mine.kfclvl"),
                  "killed editor: the player's own maps stay, one with a name like ours too");
            check(normal_start(bin) == std::nullopt, "killed editor: the start after that runs");
            check(evr::left_over_test_starts(runtime).size() == 1 && dist::take_test_maps_out(game_maps).ok() &&
                      evr::end_left_over_test_starts(runtime).ok() && as_before(),
                  "killed editor: the next start puts everything back");
        }
        {
            const auto job = play("emk2_closed_editor", nothing);
            Run        run;
            pump(*job, run, [&] { return job->stage() == JobStage::InGame; });
            check(job->stage() == JobStage::InGame && !as_before(), "closed editor CONTROL: the game runs and the test is in it");
            check(job->close() && !live_process(bin / "echovr.exe") && as_before(), "closing the editor closes the game and takes the test out");
        }
        {
            const auto job = play("emk2_closed_late", nothing);
            Run        run;
            pump(*job, run, [&] { return job->stage() == JobStage::InGame; });
            if (const std::optional<DWORD> pid = live_process(bin / "echovr.exe")) kill_process(*pid);
            check(!as_before() && job->close() && as_before(), "closing the editor right after the game ended takes the test out");
        }
    }

    // TUTLOAD: a map under the tutorial gamespace would pull r14_glb_global_tutorial in beside global_mp and never finish
    // loading, so Play refuses it before exporting; the same snapshot under global_mp is not refused for that.
    {
        ExportSnapshot tutorial = snapshot_for_export(c.session());
        tutorial.parent = "r14_glb_global_tutorial";
        PlayJob job(std::move(tutorial), request_for("emk2_tutorial_parent"), monitor);
        Run     run;
        pump_to_end(job, run);
        check(job.stage() == JobStage::Failed && run.has_issue("PLAY.TUTORIAL_PARENT") &&
                  !fs::exists(in_test_maps("emk2_tutorial_parent")) && !job.timings().launched,
              "Play of a map under r14_glb_global_tutorial is refused (PLAY.TUTORIAL_PARENT) before it stages or launches");
        ExportSnapshot section = snapshot_for_export(c.session());
        section.parent = "mpl_tutorial_hands";
        PlayJob section_job(std::move(section), request_for("emk2_tutorial_section_parent"), monitor);
        Run     section_run;
        pump_to_end(section_job, section_run);
        check(section_job.stage() == JobStage::Failed && section_run.has_issue("PLAY.TUTORIAL_PARENT"),
              "a parent that nests in r14_glb_global_tutorial (mpl_tutorial_hands) is refused too");
    }

    // The riskiest point of closing the last game: its children end a moment after it, and the next Play's
    // GAME_RUNNING check must not see one. dummy_child starts a second echovr.exe in the game's job.
    {
        dist::LaunchRequest parent{install, "dummy_child", "Social_2.0", {}, bin / "echovr.exe"};
        Result<dist::GameProcess> game = dist::launch_game(parent);
        check(game.has_value(), "close-wait CONTROL: the dummy that starts a child launched"
                                    + (game.has_value() || game.diagnostics().empty()
                                           ? std::string()
                                           : " (" + game.diagnostics().front().code + ": " + game.diagnostics().front().message + ")"));
        if (game.has_value()) {
            std::optional<std::vector<u32>> tree;
            for (int i = 0; i < 100 && !(tree && tree->size() >= 2); ++i) {
                tree = game.value().tree();
                if (!tree || tree->size() < 2) Sleep(50);
            }
            check(tree && tree->size() >= 2, "close-wait CONTROL: the game's job holds the game and its child");
            const bool closed = game.value().kill();
            const std::optional<std::vector<u32>> after = game.value().tree();
            dist::PreflightOptions scoped;
            scoped.check_game_version = false;
            scoped.running_check_scope = install;
            const Status after_close = dist::preflight(install, scoped);
            const bool seen = std::any_of(after_close.diagnostics().begin(), after_close.diagnostics().end(),
                                          [](const Diagnostic& d) { return d.code == "PLAY.GAME_RUNNING"; });
            check(closed && after && after->empty() && !seen,
                  "close-wait: kill() returns once the game and its child have both ended, so the next Play's check sees no game");
        }
    }

    // An export whose copy into the game fails is written, and says that it isn't in the game, why, and what to do.
    {
        const std::string name = "emk2_kept_out";
        JobRequest        request = request_for(name);
        request.kind = JobKind::Export;
        request.export_options.output = scratch / "kept_out" / (name + ".kfclvl");
        fs::create_directories(request.export_options.output.parent_path());
        fs::create_directories(test_maps / (name + ".kfclvl") / "in_the_way");   // a folder where the map file should go
        PlayJob job(snapshot_for_export(c.session()), request, monitor);
        Run     run;
        pump_to_end(job, run);
        std::cout << "     " << job.game_note() << "\n";
        check(job.done() && job.output() && fs::is_regular_file(*job.output()) && job.kept_out_of_game() &&
                  job.game_note().find("not put into the game") != std::string::npos && job.game_note().find("Export again") != std::string::npos,
              "export: a map that can't be copied into the game is written, and the note says why it isn't there and what to do");
    }

    // FIX6 (AUDIT6 m2): staging clears the test folder, so a self-test's Play is refused before it stages anything.
    // The self-test latch has no reset, so every block that launches a dummy game goes above this one.
    {
        const fs::path planted = test_maps / "planted_by_test.kfclvl";
        write_text(planted, "planted");
        dist::forbid_game_launch();
        PlayJob job(snapshot_for_export(c.session()), request_for("emk2_selftest_refused"), monitor);
        Run     run;
        pump_to_end(job, run);
        check(job.stage() == JobStage::Failed && run.has_issue("SELFTEST_NO_LAUNCH") && fs::exists(planted)
                  && !fs::exists(in_test_maps("emk2_selftest_refused")) && !job.timings().launched,
              "a self-test's Play is refused before staging: the test folder keeps its files and no game starts");
    }

    // FIXEXP: the self-test latch reads the game but never writes into it. With nothing saved in Settings the
    // search runs as usual, since a self-test's export classifies its files against the game's stock index.
    {
        const GameSearchPlaces unsaved = game_search_places({});
        check(unsaved.oculus_libraries == oculus_library_roots() && unsaved.default_libraries == default_oculus_libraries()
                  && !unsaved.default_libraries.empty(),
              "a self-test with no game folder in Settings still looks for the game, so its export can read the stock index");
        const GameSearchPlaces pinned = game_search_places(test_maps);
        check(pinned.saved == test_maps && pinned.oculus_libraries.empty() && pinned.default_libraries.empty(),
              "a self-test that saves a game folder in Settings is never handed another install");
        PWSTR profile_local = nullptr;
        fs::path real_nevr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &profile_local))) real_nevr = fs::path(profile_local) / "nevr";
        CoTaskMemFree(profile_local);
        const fs::path probe_map = scratch / "probe_map.kfclvl";
        write_text(probe_map, "probe");
        const fs::path real_probe_dir = real_nevr / "echoconstruct_selftest_probe" / "maps";
        const Result<fs::path> refused = dist::install_map_file(probe_map, real_probe_dir);
        check(!real_nevr.empty() && !refused.has_value() && refused.diagnostics().front().code == "SELFTEST_NO_GAME_WRITE" &&
                  !fs::exists(real_probe_dir.parent_path()),
              "a self-test never writes the profile's real nevr folder, whatever LOCALAPPDATA says");
    }

    // ── A copy never loads its own stock source. The LF4 arena copy kept parent mpl_arena_a, so the game streamed
    // stock mpl_arena_a in beside it and neither finished loading. Each stock family's copy, given its source as
    // parent, exports under the source's own parent, and no resource of it names the source level. ──
    for (const std::string level : {"mpl_arena_a"}) {
        EditorController copy;
        load_headless_sources(copy.session(), options);
        check(copy.open_stock_level(options.corpus, level).ok(), "copy parent: opened " + level);
        const std::string stock_parent = copy.session().settings().parent_level_name.value_or("");
        copy.session().set_parent_level(level);
        ExportOptions copy_options;
        copy_options.map_name = "copy_of_" + level.substr(4);
        const Result<BuiltMap> built = build_map_file(copy.session(), copy_options, "play_job_tests");
        for (const Diagnostic& d : built.diagnostics()) std::cout << "     " << d.code << ": " << d.message << "\n";
        if (!built.has_value()) {
            check(false, "copy parent: " + copy_options.map_name + " exports");
            continue;
        }
        const u64   source = static_cast<u64>(rad_hash(level));
        std::size_t naming = 0;
        for (const dist::MapResource& r : built.value().map.resources) {
            for (std::size_t i = 0; i + sizeof(u64) <= r.bytes.size(); ++i) {
                u64 word;
                std::memcpy(&word, r.bytes.data() + i, sizeof word);
                naming += word == source;
            }
        }
        const bool warned = std::ranges::any_of(built.diagnostics(), [](const Diagnostic& d) { return d.code == "EXPORT.COPY_PARENT"; });
        check(built.value().map.parent == stock_parent && naming == 0 && warned,
              "copy parent: " + copy_options.map_name + " exports under " + built.value().map.parent + " (stock " + level + " sits under "
                  + stock_parent + "), " + std::to_string(naming) + " resource word(s) name " + level + ", warned " + (warned ? "yes" : "no"));
    }

    // ── A copy's scripts never stream the stock source's sub-levels. Fission's script loads its four stages by hash,
    // and each stage's roster parent is stock fission, so the LF12 copy streamed stock fission in beside itself. The
    // copy ships a copy of each stage, its script names the copies, and each stage copy registers outside the family. ──
    // Its script also asks r14_glb_global_mp for the celebration rooms (level_script_streams.tsv).
    {
        const std::string level = "mpl_combat_fission", copy_name = "copy_of_fission";
        const auto renames = stock_copy_renames(level, copy_name);
        const auto plans = [&renames](std::string_view copy) { return std::ranges::any_of(renames, [copy](const auto& r) { return r.second == copy; }); };
        check(renames.size() == 7 && renames[0] == std::pair<std::string, std::string>{level, copy_name} && plans("copy_of_fission_cargobay")
                  && plans("copy_of_fission_mpl_combat_celebration_room_blue") && plans("copy_of_fission_mpl_combat_celebration_room_orange"),
              "copy sublevels: fission's copy plans its four stages' and both rooms' copies (" + std::to_string(renames.size()) + " renames)");
        check(stock_copy_renames(level, level).empty() && stock_copy_renames("mpl_arena_a", "copy_of_arena").empty(),
              "copy sublevels: no plan under the stock name or for a level that streams nothing");
        EditorController copy;
        load_headless_sources(copy.session(), options);
        check(copy.open_stock_level(options.corpus, level).ok(), "copy sublevels: opened " + level);
        copy.session().set_map_name(copy_name);
        const ExportSnapshot snapshot = snapshot_for_export(copy.session());
        const auto words_naming = [](const BuiltMap& built, u64 hash) {
            std::size_t n = 0;
            for (const dist::MapResource& r : built.map.resources) {
                for (std::size_t i = 0; i + sizeof(u64) <= r.bytes.size(); ++i) {
                    u64 word;
                    std::memcpy(&word, r.bytes.data() + i, sizeof word);
                    n += word == hash;
                }
            }
            for (const dist::MapScript& sc : built.map.scripts) {
                const std::span<const u8> bytes = sc.program.empty() ? sc.dll : sc.program;
                for (std::size_t i = 0; i + sizeof(u64) <= bytes.size(); ++i) {
                    u64 word;
                    std::memcpy(&word, bytes.data() + i, sizeof word);
                    n += word == hash;
                }
            }
            return n;
        };
        const auto stock_stage_words = [&](const BuiltMap& built) {
            std::size_t n = 0;
            for (std::size_t i = 1; i < renames.size(); ++i) n += words_naming(built, static_cast<u64>(rad_hash(renames[i].first)));
            return n;
        };
        ExportOptions plain;
        plain.map_name = copy_name;
        const Result<BuiltMap> unplanned = build_map_file(snapshot, plain, "play_job_tests");
        check(unplanned.has_value() && stock_stage_words(unplanned.value()) > 0,
              "copy sublevels: must-fail: without the plan the copy's script names the stock stages ("
                  + std::to_string(unplanned.has_value() ? stock_stage_words(unplanned.value()) : 0) + " words)");
        ExportOptions planned = plain;
        planned.level_renames = renames;
        const Result<BuiltMap> built = build_map_file(snapshot, planned, "play_job_tests");
        for (const Diagnostic& d : built.diagnostics()) std::cout << "     " << d.code << ": " << d.message << "\n";
        std::size_t copy_words = 0;
        if (built.has_value()) {
            for (std::size_t i = 1; i < renames.size(); ++i) copy_words += words_naming(built.value(), static_cast<u64>(rad_hash(renames[i].second)));
        }
        check(built.has_value() && stock_stage_words(built.value()) == 0 && copy_words > 0,
              "copy sublevels: the copy names no stock stage and " + std::to_string(copy_words) + " words name the stage copies");
        // A stage's stock parent is fission, which the family copies, so its copy registers under the copy's own parent;
        // a celebration room's stock parent, r14_glb_global_mp, is not copied and stays.
        const std::string war_room = built.has_value() ? built.value().map.parent : std::string();
        for (std::size_t i = 1; i < renames.size(); ++i) {
            const bool hosted = renames[i].first.starts_with("mpl_combat_celebration_room_");
            const std::string expected_parent = hosted ? "r14_glb_global_mp" : war_room;
            ExportOptions member;
            member.map_name = renames[i].second;
            member.level_renames = renames;
            member.parent_outside_family = true;
            const Result<BuiltMap> stage = build_family_copy(snapshot, renames[i].first, member, "play_job_tests");
            for (const Diagnostic& d : stage.diagnostics()) {
                if (d.severity == Severity::Blocking) std::cout << "     " << d.code << ": " << d.message << "\n";
            }
            check(stage.has_value() && stage.value().map.parent == expected_parent && stock_stage_words(stage.value()) == 0
                      && words_naming(stage.value(), static_cast<u64>(rad_hash(level))) == 0,
                  "copy sublevels: " + member.map_name + " builds under " + (stage.has_value() ? stage.value().map.parent : std::string("-"))
                      + " (expected " + expected_parent + "), naming no stock sub-level or stock " + level);
        }
    }

    // ── The donor fallback through the editor commands. Delete never removes a team's last spawn point
    // (VAL.SPAWN.DELETE), so a level with none is one the game ships without any: tutorial_master. ──
    {
        EditorController lobby;
        load_headless_sources(lobby.session(), options);
        check(lobby.open_stock_level(options.corpus, "mpl_tutorial_master").ok() &&
                  model::gameplay::read_gameplay(lobby.document()).spawns.empty(),
              "donor: opened mpl_tutorial_master, which has no spawn point");
        EditOps ops;
        ops.add_template = [&lobby](const model::Document& doc, const persist::ActorTemplate& copy, const Transform& at) {
            return persist::author_add(doc, copy, at, lobby.session().settings().level_name);
        };
        lobby.set_edit_ops(std::move(ops));
        const Status added = lobby.add_spawn(model::gameplay::Team::Social);
        const auto borrowed = std::ranges::find_if(added.diagnostics(), [](const Diagnostic& d) { return d.code == "GAMEPLAY.SPAWN.BORROWED"; });
        const std::string info = borrowed == added.diagnostics().end() ? std::string() : borrowed->message;
        for (const Diagnostic& d : added.diagnostics()) std::cout << "     " << d.code << ": " << d.message << "\n";
        check(added.ok() && model::gameplay::read_gameplay(lobby.document()).spawns.size() == 1 && info.find("a copy of mpl_") != std::string::npos,
              "donor: Add Spawn Point copies another level's spawn, and the info line names it: \"" + info + "\"");

        // The project's own launch arguments survive save and reopen; a project without them stores none.
        const fs::path project = scratch / "launch_args.emk2";
        const std::string own = "-noovr \"-mp folder\"";
        lobby.session().set_play_launch_args(own);
        check(lobby.save_project(project).ok(), "launch args: saved " + project.string());
        EditorController reopened;
        load_headless_sources(reopened.session(), options);
        check(reopened.open_project(project).ok() && reopened.session().settings().play_launch_args == own,
              "launch args: the reopened project holds its own launch arguments");
        reopened.session().set_play_launch_args(std::nullopt);
        check(reopened.save_project(project).ok(), "launch args: saved again without them");
        EditorController cleared;
        load_headless_sources(cleared.session(), options);
        check(cleared.open_project(project).ok() && !cleared.session().settings().play_launch_args,
              "launch args: cleared, the reopened project uses the Play settings' arguments");
    }

    // ── Deleting every spawn point is allowed. Play and export then stop on one issue per empty team, whose
    // one-click fix borrows a spawn from a stock level (none is left to copy), after which they go ahead. ──
    {
        EditorController lobby;
        load_headless_sources(lobby.session(), options);
        check(lobby.open_stock_level(options.corpus, "mpl_lobby_b2").ok(), "no spawns: opened mpl_lobby_b2");
        EditOps ops;
        ops.add_template = [&lobby](const model::Document& doc, const persist::ActorTemplate& copy, const Transform& at) {
            return persist::author_add(doc, copy, at, lobby.session().settings().level_name);
        };
        ops.remove = [](const model::Document& d, std::span<const ActorId> ids) { return persist::author_delete(d, ids); };
        lobby.set_edit_ops(std::move(ops));
        lobby.session().set_rules_preset("social");
        check(lobby.refuse_on_validation_errors("Play").ok(), "no spawns: control: the stock lobby plays");
        std::vector<ActorId> spawns;
        for (const model::gameplay::Spawn& s : model::gameplay::read_gameplay(lobby.document()).spawns) spawns.push_back(s.actor);
        lobby.select(spawns, SelectMode::Replace);
        const Status deleted = lobby.delete_selected();
        check(deleted.ok() && !spawns.empty() && model::gameplay::read_gameplay(lobby.document()).spawns.empty(),
              "no spawns: all " + std::to_string(spawns.size()) + " spawn points delete");
        const std::vector<model::ValidationIssue> issues(lobby.validation().issues().begin(), lobby.validation().issues().end());
        // A stored social map says it through its mode row (VAL.MODE.SOCIAL.SPAWNS), which then offers the fix.
        const auto empty = std::ranges::find_if(issues, &model::ValidationIssue::adds_spawns);
        check(std::ranges::count_if(issues, &model::ValidationIssue::adds_spawns) == 1
                  && std::ranges::count(issues, std::string("VAL.SPAWN.TEAM_EMPTY"), &model::ValidationIssue::code)
                         + std::ranges::count(issues, std::string("VAL.MODE.SOCIAL.SPAWNS"), &model::ValidationIssue::code) == 1,
              "no spawns: one issue says it and offers the fix: " + (empty == issues.end() ? std::string("none") : empty->code + " \"" + empty->message + "\""));
        check(!lobby.refuse_on_validation_errors("Play").ok(), "no spawns: Play stops on it");
        const Status fixed = lobby.add_missing_spawns({0, 0, 0});
        const auto borrowed = std::ranges::find(fixed.diagnostics(), std::string("GAMEPLAY.SPAWN.BORROWED"), &Diagnostic::code);
        check(fixed.ok() && borrowed != fixed.diagnostics().end() && model::gameplay::read_gameplay(lobby.document()).spawns.size() == 1,
              "no spawns: Add spawn points borrows one from a stock level: \""
                  + (borrowed == fixed.diagnostics().end() ? std::string() : borrowed->message) + "\"");
        check(lobby.refuse_on_validation_errors("Play").ok() && lobby.refuse_on_validation_errors("Export").ok(),
              "no spawns: Play and export go ahead after the fix");
        if (lobby.validation().errors() != 0) {
            for (const model::ValidationIssue& i : lobby.validation().issues()) std::cout << "     " << i.code << ": " << i.message << "\n";
        }
    }

    check(!monitor->running(), "no dummy game is left running");
    monitor->stop();
    const std::optional<std::vector<DWORD>> leftovers = processes_running(bin / "echovr.exe");
    check(leftovers && leftovers->empty(), "no echovr.exe from the fake install survives the test, tracked or not");
    if (leftovers) {
        for (const DWORD pid : *leftovers) kill_process(pid);
    }
    test_copy_game_folders(scratch / "test_copy");
    std::cout << (g_failures == 0 ? "PLAY_JOB PASS" : "PLAY_JOB FAIL") << ", " << g_failures << " failed\n";
    return g_failures == 0 ? 0 : 1;
}

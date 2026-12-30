#include "host_block_test.hpp"

#include <windows.h>

#include <intrin.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

#include "ui_notice.hpp"

namespace {

namespace ml = echo::maploader;

BlockTally g_tally;

void expect(bool ok, const std::string& what) {
    ++g_tally.checks;
    if (!ok) {
        ++g_tally.failures;
        std::printf("\n  FAIL: %s\n", what.c_str());
    }
}

CRITICAL_SECTION* peb_loader_lock() {
    const auto* peb = reinterpret_cast<const std::uint8_t*>(__readgsqword(0x60));
    return *reinterpret_cast<CRITICAL_SECTION* const*>(peb + 0x110);
}

bool user32_loaded() {
    return GetModuleHandleW(L"user32.dll") != nullptr;
}

ml::BlockInfo fake_block(ml::BlockInfo::Kind kind, bool target_is_map, std::size_t resident, std::size_t samples) {
    ml::BlockInfo info{};
    info.kind = kind;
    info.level = 0x576ED3F8428EBC4BULL;
    info.level_label = target_is_map ? "zeta_arena" : "mpl_arena_a";
    info.played = "neon_court";
    info.target_is_map = target_is_map;
    info.resident = resident;
    for (std::size_t i = 0; i < samples; ++i) info.sample.push_back({0x607D858C90268F9AULL, 0xA1 + i});
    return info;
}

// ---- child side --------------------------------------------------------------------------------

HANDLE g_child_log = INVALID_HANDLE_VALUE;
HANDLE g_notice_logged = nullptr;

void child_log(std::string_view line) {
    std::string text(line);
    text += "\r\n";
    DWORD written = 0;
    WriteFile(g_child_log, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    if (line.rfind("loader.notice ", 0) == 0) SetEvent(g_notice_logged);
}

void log_user32(const char* when) {
    child_log(std::string("child.user32.") + when + " loaded=" + (user32_loaded() ? "1" : "0"));
}

int child_block(const std::wstring& mode, std::uint32_t cap_ms) {
    log_user32("before");
    const ml::BlockInfo info = fake_block(ml::BlockInfo::Kind::Conflict, false, 7, 6);
    if (mode == L"ui-locked") EnterCriticalSection(peb_loader_lock());
    ml::block_and_exit(info, child_log, cap_ms);
}

// Resolved only after the helper has loaded user32, so this exe never imports it.
struct BoxProbe {
    using FnFindWindowW = HWND(WINAPI*)(LPCWSTR, LPCWSTR);
    using FnGetDlgItemTextW = UINT(WINAPI*)(HWND, int, LPWSTR, int);
    using FnPostMessageW = BOOL(WINAPI*)(HWND, UINT, WPARAM, LPARAM);
    FnFindWindowW     find = nullptr;
    FnGetDlgItemTextW text = nullptr;
    FnPostMessageW    post = nullptr;

    BoxProbe() {
        if (const HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
            find = reinterpret_cast<FnFindWindowW>(GetProcAddress(user32, "FindWindowW"));
            text = reinterpret_cast<FnGetDlgItemTextW>(GetProcAddress(user32, "GetDlgItemTextW"));
            post = reinterpret_cast<FnPostMessageW>(GetProcAddress(user32, "PostMessageW"));
        }
    }

    // The message box's static text (control 0xFFFF), newlines as '|', once it reads `expected`.
    std::string wait_for(std::wstring_view expected, HWND& box) const {
        std::wstring seen;
        for (int i = 0; i < 100 && find && text; ++i, Sleep(100)) {
            box = find(L"#32770", L"Echo VR custom maps");
            if (!box) continue;
            wchar_t buffer[512]{};
            text(box, 0xFFFF, buffer, 512);
            seen = buffer;
            if (seen == expected) break;
        }
        std::string out;
        for (const wchar_t c : seen) out += c == L'\n' ? '|' : static_cast<char>(c);
        return out;
    }
};

int child_notice(const std::wstring& mode) {
    log_user32("before");
    ml::set_notice_log(child_log);
    ml::queue_notice(L"first line");
    ml::queue_notice(L"second line");
    ml::queue_notice(L"first line");

    EnterCriticalSection(peb_loader_lock());
    ml::flush_notices();
    Sleep(100);
    log_user32("locked");
    LeaveCriticalSection(peb_loader_lock());

    const auto start = std::chrono::steady_clock::now();
    ml::flush_notices();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    child_log("child.flush returned ms=" + std::to_string(elapsed.count()));
    if (mode == L"ui") {
        const bool logged = WaitForSingleObject(g_notice_logged, 10000) == WAIT_OBJECT_0;
        child_log(std::string("child.helper logged=") + (logged ? "1" : "0"));
        const BoxProbe probe;
        HWND           box = nullptr;
        child_log("child.box1 text=" + probe.wait_for(L"first line\n\nsecond line", box));
        ml::queue_notice(L"third line");
        ml::queue_notice(L"second line");
        ml::flush_notices();
        const bool posted = box && probe.post && probe.post(box, WM_CLOSE, 0, 0);
        child_log(std::string("child.box1 close posted=") + (posted ? "1" : "0"));
        child_log("child.box2 text=" + probe.wait_for(L"third line", box));
    } else {
        Sleep(300);
    }
    log_user32("after");
    // The notice box may still be up; nobody waits on it, and neither does this process.
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}

DWORD WINAPI load_version_dll(void* done) {
    LoadLibraryW(L"version.dll");
    SetEvent(static_cast<HANDLE>(done));
    return 0;
}

// Proves PEB+0x110 is the loader lock: while it is held, another thread can neither start nor load a DLL.
int child_lockprobe() {
    const bool preloaded = GetModuleHandleW(L"version.dll") != nullptr;
    const HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    EnterCriticalSection(peb_loader_lock());
    const bool held = ml::loader_lock_held();
    const HANDLE worker = CreateThread(nullptr, 0, load_version_dll, done, 0, nullptr);
    const bool blocked = WaitForSingleObject(done, 500) == WAIT_TIMEOUT;
    LeaveCriticalSection(peb_loader_lock());
    const bool released = WaitForSingleObject(done, 10000) == WAIT_OBJECT_0;
    child_log(std::string("child.lockprobe preloaded=") + (preloaded ? "1" : "0") + " held=" + (held ? "1" : "0") +
              " blocked=" + (blocked ? "1" : "0") + " released=" + (released ? "1" : "0") +
              " held_after=" + (ml::loader_lock_held() ? "1" : "0") + " worker=" + (worker ? "1" : "0"));
    return 0;
}

// ---- parent side -------------------------------------------------------------------------------

struct ChildRun {
    DWORD       exit_code = 0xFFFFFFFF;
    long long   ms = 0;
    bool        finished = false;
    std::string log;
};

std::string read_file(const std::wstring& path) {
    std::string text;
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return text;
    char  buffer[4096];
    DWORD got = 0;
    while (ReadFile(file, buffer, sizeof buffer, &got, nullptr) && got > 0) text.append(buffer, got);
    CloseHandle(file);
    return text;
}

ChildRun run_child(const std::wstring& args, const std::wstring& log_path) {
    ChildRun run;
    DeleteFileW(log_path.c_str());
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring command = L"\"" + std::wstring(exe) + L"\" " + args;
    STARTUPINFOW        startup{sizeof startup};
    PROCESS_INFORMATION process{};
    const auto          start = std::chrono::steady_clock::now();
    if (!CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process)) {
        return run;
    }
    run.finished = WaitForSingleObject(process.hProcess, 30000) == WAIT_OBJECT_0;
    run.ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    if (!run.finished) TerminateProcess(process.hProcess, 0xDEAD);
    GetExitCodeProcess(process.hProcess, &run.exit_code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    run.log = read_file(log_path);
    return run;
}

bool has(const std::string& log, std::string_view text) {
    return log.find(text) != std::string::npos;
}

// Every needle present, in this order.
bool in_order(const std::string& log, std::initializer_list<std::string_view> needles) {
    std::size_t at = 0;
    for (const std::string_view needle : needles) {
        at = log.find(needle, at);
        if (at == std::string::npos) return false;
        at += needle.size();
    }
    return true;
}

std::vector<std::string> imported_dlls(HMODULE module) {
    std::vector<std::string> names;
    const auto* base = reinterpret_cast<const std::uint8_t*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY& imports = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (imports.VirtualAddress != 0) {
        for (const auto* d = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + imports.VirtualAddress); d->Name; ++d) {
            names.emplace_back(reinterpret_cast<const char*>(base + d->Name));
        }
    }
    const IMAGE_DATA_DIRECTORY& delayed = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
    if (delayed.VirtualAddress != 0) {
        for (const auto* d = reinterpret_cast<const IMAGE_DELAYLOAD_DESCRIPTOR*>(base + delayed.VirtualAddress);
             d->DllNameRVA; ++d) {
            names.emplace_back(reinterpret_cast<const char*>(base + d->DllNameRVA));
        }
    }
    return names;
}

void test_headless_parse() {
    expect(ml::headless(L"echovr.exe -headless"), "-headless");
    expect(ml::headless(L"echovr.exe -level mpl_arena_a -SERVER"), "-SERVER, any case, last");
    expect(ml::headless(L"echovr.exe\t\"-server\" -level x"), "a quoted -server after a tab");
    expect(!ml::headless(L""), "empty command line");
    expect(!ml::headless(L"echovr.exe -serverx -headlessly --headless -level server"), "only whole -headless / -server tokens");
    expect(!ml::headless(L"\"C:\\games\\a -server b\\echovr.exe\" -level x"), "-server inside a quoted path");
    expect(!ml::headless(L"C:\\games\\-server\\echovr.exe"), "-server as a path component");
}

void test_queue() {
    ml::NoticeQueue q;
    expect(!q.pending(), "a new queue has nothing pending");
    expect(q.push(L"b format"), "first line queued");
    expect(q.push(L"a shadowed"), "second line queued");
    expect(!q.push(L"b format"), "an identical line is not queued twice");
    expect(q.pending(), "pending after pushes");
    const std::vector<std::wstring> first = q.take();
    expect(first == std::vector<std::wstring>{L"b format", L"a shadowed"}, "take returns queue order, deduplicated");
    expect(!q.pending() && q.take().empty(), "a second take has nothing");
    expect(!q.push(L"a shadowed"), "a line already shown is not shown again");
    expect(q.push(L"c adds failed"), "a new line after a take");
    expect(q.take() == std::vector<std::wstring>{L"c adds failed"}, "the next take has only the new line");
    expect(ml::notice_box_text(first) == L"b format\n\na shadowed", "one box: lines in order, a blank line between");
    expect(ml::notice_box_text({}).empty(), "no lines, no text");
}

void test_texts() {
    using Kind = ml::BlockInfo::Kind;
    expect(ml::block_box_text(fake_block(Kind::Conflict, false, 7, 0)) ==
               L"This game session played the custom map 'neon_court', which changed 7 game files that are still "
               L"loaded. Restart the game to play normal matches.",
           "stock target text");
    expect(ml::block_box_text(fake_block(Kind::Conflict, true, 1, 0)) ==
               L"This game session played the custom map 'neon_court', which changed 1 game file that is still "
               L"loaded. Restart the game to play 'zeta_arena'.",
           "map target text, one file");
    expect(ml::block_box_text(fake_block(Kind::Unknown, false, 3, 0)) ==
               L"The custom map loader could not check whether files changed by 'neon_court' are still loaded. "
               L"Restart the game to continue.",
           "unknown text");
    ml::BlockInfo utf8 = fake_block(Kind::Conflict, true, 2, 0);
    utf8.played = "caf\xC3\xA9";
    expect(ml::block_box_text(utf8).find(L"'caf\u00E9'") != std::wstring::npos, "UTF-8 map names are widened");

    expect(ml::block_log_line(fake_block(Kind::Conflict, false, 7, 6)) ==
               "loader.block kind=conflict level=0x576ED3F8428EBC4B (mpl_arena_a) played=neon_court resident=7 keys: "
               "0x607D858C90268F9A:0x00000000000000A1 0x607D858C90268F9A:0x00000000000000A2 "
               "0x607D858C90268F9A:0x00000000000000A3 0x607D858C90268F9A:0x00000000000000A4 "
               "0x607D858C90268F9A:0x00000000000000A5 exit=0xEC19",
           "block log line: the first 5 keys only");
    expect(ml::block_log_line(fake_block(Kind::Unknown, false, 0, 0)) ==
               "loader.block kind=unknown level=0x576ED3F8428EBC4B (mpl_arena_a) played=neon_court resident=0 keys: "
               "none exit=0xEC19",
           "block log line: unknown, no keys");
    expect(ml::kBlockExitCode == 0xEC19u && ml::kBlockWaitCapMs == 60000, "exit code 0xEC19, cap 60 s");
}

void test_children(const std::wstring& dir) {
    const std::wstring log = dir + L"\\child.log";

    for (const std::string& dll : imported_dlls(GetModuleHandleW(nullptr))) {
        expect(_stricmp(dll.c_str(), "user32.dll") != 0, "host test exe imports " + dll + " statically");
    }

    ChildRun r = run_child(L"--child-lockprobe \"" + log + L"\"", log);
    expect(r.finished && r.exit_code == 0 && has(r.log, "preloaded=0 held=1 blocked=1 released=1 held_after=0 worker=1"),
           "PEB+0x110 is the loader lock (held, blocks a new thread's start, released): " + r.log);

    r = run_child(L"--child-block headless \"" + log + L"\" 300 -headless", log);
    expect(r.finished && r.exit_code == ml::kBlockExitCode, "headless block exits 0xEC19, got " + std::to_string(r.exit_code));
    expect(in_order(r.log, {"child.user32.before loaded=0", "loader.block kind=conflict level=0x576ED3F8428EBC4B"}),
           "headless block: user32 not loaded before the call, then loader.block: " + r.log);
    expect(!has(r.log, "loader.block.ui"), "headless block shows nothing");

    r = run_child(L"--child-block ui \"" + log + L"\" 300", log);
    expect(r.finished && r.exit_code == ml::kBlockExitCode, "ui block exits 0xEC19, got " + std::to_string(r.exit_code));
    expect(in_order(r.log, {"child.user32.before loaded=0", "loader.block kind=conflict", "exit=0xEC19",
                            "loader.block.ui timeout after 300 ms"}),
           "ui block: loader.block, then the box times out at the cap: " + r.log);
    expect(r.ms >= 300 && r.ms < 300 + 2000, "ui block waits the cap, then exits (" + std::to_string(r.ms) + " ms)");

    r = run_child(L"--child-block ui-locked \"" + log + L"\" 20000", log);
    expect(r.finished && r.exit_code == ml::kBlockExitCode, "locked block exits 0xEC19, got " + std::to_string(r.exit_code));
    expect(in_order(r.log, {"loader.block kind=conflict", "loader.block.ui unavailable: block_and_exit ran under the loader lock"}),
           "under the loader lock no box thread is started: " + r.log);
    expect(r.ms < 10000, "and nothing waits the cap (" + std::to_string(r.ms) + " ms)");

    r = run_child(L"--child-notice ui \"" + log + L"\"", log);
    expect(r.finished && r.exit_code == 0, "notice child exits 0, got " + std::to_string(r.exit_code));
    expect(in_order(r.log, {"child.user32.before loaded=0", "loader.notice.deferred flush_notices ran under the loader lock",
                            "child.user32.locked loaded=0", "child.flush returned"}),
           "a flush under the loader lock starts nothing and loads nothing: " + r.log);
    expect(in_order(r.log, {"child.flush returned", "loader.notice 2 lines", "child.helper logged=1", "child.user32.after loaded=1"}),
           "the next flush returns, then the helper shows both deduplicated lines through a dynamic user32: " + r.log);
    expect(in_order(r.log, {"child.box1 text=first line||second line\r\n", "child.box2 text=third line\r\n"}),
           "one box with the lines in queue order; a line queued while it is up gets the next box, a shown one never: " +
               r.log);
    const std::size_t ms_at = r.log.find("child.flush returned ms=");
    expect(ms_at != std::string::npos && std::atoi(r.log.c_str() + ms_at + 24) < 1000,
           "flush_notices does not wait on the box");

    r = run_child(L"--child-notice headless \"" + log + L"\" -headless", log);
    expect(r.finished && r.exit_code == 0, "headless notice child exits 0, got " + std::to_string(r.exit_code));
    expect(in_order(r.log, {"child.user32.locked loaded=0", "loader.notice 2 lines (headless: log only)", "child.flush returned",
                            "child.user32.after loaded=0"}),
           "headless: the lines are logged, user32 is never loaded: " + r.log);
    DeleteFileW(log.c_str());
}

}  // namespace

bool is_notice_child(const wchar_t* mode) {
    const std::wstring_view m(mode);
    return m == L"--child-block" || m == L"--child-notice" || m == L"--child-lockprobe";
}

int run_notice_child(int argc, wchar_t** argv) {
    const std::wstring mode = argv[1];
    const bool         probe = mode == L"--child-lockprobe";
    const int          needed = probe ? 3 : mode == L"--child-notice" ? 4 : 5;
    if (argc < needed) return 2;
    g_child_log = CreateFileW(argv[probe ? 2 : 3], GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    g_notice_logged = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (g_child_log == INVALID_HANDLE_VALUE) return 2;
    if (probe) return child_lockprobe();
    if (mode == L"--child-notice") return child_notice(argv[2]);
    return child_block(argv[2], static_cast<std::uint32_t>(_wtoi(argv[4])));
}

BlockTally test_d2c_notice_block(const std::wstring& scratch_dir) {
    g_tally = {};
    test_headless_parse();
    test_queue();
    test_texts();
    test_children(scratch_dir);
    return g_tally;
}

#include <echo/foundation/crash_handler.hpp>

#include <echo/foundation/app_data.hpp>
#include <echo/foundation/secret_ranges.hpp>
#include <echo/foundation/work_counters.hpp>

#include <windows.h>
#include <dbghelp.h>
#include <psapi.h>

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <memory>
#include <new>

// The dump is written by a helper: this same exe, started by install() with kHelperSwitch. A process
// that dumps itself suspends its other threads and can then wait forever for the loader lock one of
// them holds (CDN_UP_INTEG: about 1 run in 10 under load); the waiting thread that should time it out
// is suspended too. From outside, nothing waits on that lock. The crashing process only fills
// g_handoff, signals the helper and waits, at most kDumpTimeoutMs: no heap, no locks, a few hundred
// bytes of stack (the crashing thread may have overflowed its own). Without a live helper it writes
// the log line alone.
namespace echo::crash {
namespace {

using MiniDumpWriteDumpFn = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION,
                                          PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);

constexpr DWORD       kAbortCode = 0xE0000001;
constexpr DWORD       kPureCallCode = 0xE0000002;
constexpr DWORD       kOutOfMemoryCode = 0xE0000003;
constexpr std::size_t kMaxListed = 64;
constexpr DWORD       kDumpTimeoutMs = 20'000;
constexpr wchar_t     kHelperSwitch[] = L"--echo-crash-helper";

struct Range {
    ULONG64 base;
    ULONG   size;
};

// Everything a report needs, in the crashing process. The helper copies it out with ReadProcessMemory.
struct Handoff {
    wchar_t folder[MAX_PATH];
    char    version[64];
    DWORD   thread;
    DWORD   code;
    ULONG64 exception;  // EXCEPTION_POINTERS* in the crashing process
    ULONG64 exception_address;
    ULONG   cut_count;
    Range   cut[secret_ranges::kSlots];  // secret buffers, left out of the dump (CDN_UPLOAD_DESIGN M6)
};

struct Helper {
    HANDLE process = nullptr;
    HANDLE request = nullptr;
    HANDLE done = nullptr;
};

Handoff             g_handoff;
Helper              g_helper;
MiniDumpWriteDumpFn g_write_dump = nullptr;
std::atomic<bool>   g_crash_reported{false};
std::atomic<bool>   g_oom_reported{false};
std::atomic<bool>   g_handoff_busy{false};
wchar_t             g_listed[kMaxListed][MAX_PATH];
HMODULE             g_modules[1024];

const char* kind_of(DWORD code) {
    switch (code) {
        case kAbortCode: return "abort";
        case kPureCallCode: return "pure-call";
        case kOutOfMemoryCode: return "out-of-memory";
        default: return "exception";
    }
}

void load_dbghelp() {
    if (const HMODULE dbghelp = LoadLibraryW(L"dbghelp.dll"))
        g_write_dump = reinterpret_cast<MiniDumpWriteDumpFn>(GetProcAddress(dbghelp, "MiniDumpWriteDump"));
}

void write_line(const wchar_t* path, const char* text) {
    const HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(file, text, static_cast<DWORD>(std::strlen(text)), &written, nullptr);
    CloseHandle(file);
}

void delete_older_dumps(const wchar_t* folder) {
    wchar_t pattern[MAX_PATH];
    if (swprintf_s(pattern, L"%s\\%s*.dmp", folder, kDumpPrefix) < 0) return;
    WIN32_FIND_DATAW found;
    const HANDLE search = FindFirstFileW(pattern, &found);
    if (search == INVALID_HANDLE_VALUE) return;
    std::size_t count = 0;
    do {
        if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 && count < kMaxListed)
            wcscpy_s(g_listed[count++], found.cFileName);
    } while (FindNextFileW(search, &found));
    FindClose(search);

    // Names carry the time as YYYYMMDD-HHMMSSmmm, so name order is age order: newest first after this.
    for (std::size_t i = 1; i < count; ++i) {
        for (std::size_t k = i; k > 0 && std::wcscmp(g_listed[k - 1], g_listed[k]) < 0; --k) {
            wchar_t swap[MAX_PATH];
            wcscpy_s(swap, g_listed[k]);
            wcscpy_s(g_listed[k], g_listed[k - 1]);
            wcscpy_s(g_listed[k - 1], swap);
        }
    }
    for (std::size_t i = kKeptDumps; i < count; ++i) {
        wchar_t path[MAX_PATH];
        if (swprintf_s(path, L"%s\\%s", folder, g_listed[i]) < 0) continue;
        DeleteFileW(path);
        const std::size_t length = std::wcslen(path);
        if (length > 4) {
            wcscpy_s(path + length - 4, MAX_PATH - (length - 4), L".log");
            DeleteFileW(path);
        }
    }
}

// secret_ranges::for_each neither locks nor allocates, so the crashing process collects the ranges itself.
void collect_secret(const void* p, std::size_t n, void* context) {
    auto& handoff = *static_cast<Handoff*>(context);
    if (handoff.cut_count < secret_ranges::kSlots && n > 0)
        handoff.cut[handoff.cut_count++] = {reinterpret_cast<ULONG64>(p), static_cast<ULONG>(n)};
}

void collect_secrets(Handoff& handoff) {
    handoff.cut_count = 0;
    if (!perf::mutant("dump-keeps-secrets")) secret_ranges::for_each(collect_secret, &handoff);
}

struct CutCursor {
    const Handoff* report;
    ULONG          next;
};

BOOL CALLBACK dump_callback(void* param, const PMINIDUMP_CALLBACK_INPUT input, PMINIDUMP_CALLBACK_OUTPUT output) {
    switch (input->CallbackType) {
        case IncludeModuleCallback:
        case IncludeThreadCallback:
        case ModuleCallback:
        case ThreadCallback:
        case ThreadExCallback: return TRUE;
        case RemoveMemoryCallback: {
            auto& cursor = *static_cast<CutCursor*>(param);
            if (cursor.next >= cursor.report->cut_count) return FALSE;
            output->MemoryBase = cursor.report->cut[cursor.next].base;
            output->MemorySize = cursor.report->cut[cursor.next].size;
            ++cursor.next;
            return TRUE;
        }
        default: return FALSE;
    }
}

// The dump of `process`, without `report`'s secret ranges. On failure `error` holds GetLastError.
bool write_dump(HANDLE process, DWORD pid, HANDLE file, const Handoff& report, DWORD& error) {
    MINIDUMP_EXCEPTION_INFORMATION info{report.thread, reinterpret_cast<EXCEPTION_POINTERS*>(report.exception), TRUE};
    // Not a full-memory dump: the process this is for died at tens of GB.
    const auto type = static_cast<MINIDUMP_TYPE>(MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithThreadInfo
                                                 | MiniDumpWithUnloadedModules);
    CutCursor                     cursor{&report, 0};
    MINIDUMP_CALLBACK_INFORMATION callback{dump_callback, &cursor};
    // A DLL mid-load or mid-unload in the target fails the dump with ERROR_BAD_LENGTH (about 1 crash in
    // 10 while four threads load DLLs); the threads resume between attempts and the loader moves on.
    for (int attempt = 0; attempt < 10; ++attempt) {
        SetFilePointer(file, 0, nullptr, FILE_BEGIN);
        SetEndOfFile(file);
        cursor.next = 0;
        if (g_write_dump(process, pid, file, type, report.exception != 0 ? &info : nullptr, nullptr, &callback)) return true;
        error = GetLastError();
    }
    return false;
}

// Made at the first report, never at install: a folder that appears whenever the editor starts would
// change which app-data folder is the user's.
void create_folder(const wchar_t* folder) {
    wchar_t prefix[MAX_PATH];
    wcscpy_s(prefix, folder);
    for (wchar_t* cut = prefix; *cut != L'\0'; ++cut) {
        if (*cut != L'\\' && *cut != L'/') continue;
        const wchar_t separator = *cut;
        *cut = L'\0';
        CreateDirectoryW(prefix, nullptr);
        *cut = separator;
    }
    CreateDirectoryW(prefix, nullptr);
}

// The base of the module in `process` that holds `address`, with its file name in `path`; 0 when none does.
ULONG64 module_at(HANDLE process, ULONG64 address, wchar_t (&path)[MAX_PATH]) {
    DWORD bytes = 0;
    if (address == 0 || !EnumProcessModulesEx(process, g_modules, sizeof g_modules, &bytes, LIST_MODULES_ALL)) return 0;
    const DWORD listed = bytes / sizeof(HMODULE);
    const DWORD count = listed < _countof(g_modules) ? listed : static_cast<DWORD>(_countof(g_modules));
    for (DWORD i = 0; i < count; ++i) {
        MODULEINFO info{};
        if (!GetModuleInformation(process, g_modules[i], &info, sizeof info)) continue;
        const ULONG64 base = reinterpret_cast<ULONG64>(info.lpBaseOfDll);
        if (address < base || address - base >= info.SizeOfImage) continue;
        if (GetModuleFileNameExW(process, g_modules[i], path, MAX_PATH) == 0) wcscpy_s(path, L"?");
        return base;
    }
    return 0;
}

// Writes the one-line .log for the crash `report` describes in `process`, and with `with_dump` the
// `<prefix><time>-<pid>.dmp` beside it.
void write_report(HANDLE process, DWORD pid, const Handoff& report, bool with_dump) {
    create_folder(report.folder);
    SYSTEMTIME now;
    GetLocalTime(&now);
    wchar_t stem[MAX_PATH];
    if (swprintf_s(stem, L"%s\\%s%04u%02u%02u-%02u%02u%02u%03u-%lu", report.folder, kDumpPrefix, now.wYear, now.wMonth,
                   now.wDay, now.wHour, now.wMinute, now.wSecond, now.wMilliseconds, pid) < 0)
        return;
    wchar_t dump_path[MAX_PATH];
    wchar_t log_path[MAX_PATH];
    if (swprintf_s(dump_path, L"%s.dmp", stem) < 0 || swprintf_s(log_path, L"%s.log", stem) < 0) return;

    bool  dumped = false;
    DWORD dump_error = 0;
    if (with_dump && g_write_dump != nullptr) {
        const HANDLE file = CreateFileW(dump_path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            dumped = write_dump(process, pid, file, report, dump_error);
            CloseHandle(file);
        }
    }

    wchar_t        module_path[MAX_PATH] = L"?";
    const ULONG64  module = module_at(process, report.exception_address, module_path);
    const wchar_t* module_name = std::wcsrchr(module_path, L'\\');
    module_name = module_name != nullptr ? module_name + 1 : module_path;
    char module_utf8[MAX_PATH * 3];
    if (WideCharToMultiByte(CP_UTF8, 0, module_name, -1, module_utf8, sizeof module_utf8, nullptr, nullptr) == 0)
        strcpy_s(module_utf8, "?");
    const unsigned long long offset = module != 0 ? report.exception_address - module : 0;

    char outcome[32];
    if (dumped) strcpy_s(outcome, "written");
    else if (!with_dump) strcpy_s(outcome, "failed no-helper");
    else std::snprintf(outcome, sizeof outcome, "failed error=0x%08lX", dump_error);
    char line[1024];
    std::snprintf(line, sizeof line, "%04u-%02u-%02u %02u:%02u:%02u code=0x%08lX kind=%s at=%s+0x%llX version=%s dump=%s\r\n",
                  now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, report.code, kind_of(report.code),
                  module_utf8, offset, report.version, outcome);
    write_line(log_path, line);
    if (with_dump) delete_older_dumps(report.folder);
}

HANDLE  g_parent = nullptr;
Handoff g_request;

DWORD WINAPI helper_worker(void*) {
    write_report(g_parent, GetProcessId(g_parent), g_request, true);
    return 0;
}

int run_helper(HANDLE parent, HANDLE request, HANDLE done, ULONG64 handoff_address) {
    load_dbghelp();
    g_parent = parent;
    for (;;) {
        // A pending request outranks the parent's exit: index 0 wins when both are signalled.
        const HANDLE waits[] = {request, parent};
        if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0) return 0;
        SIZE_T read = 0;
        if (ReadProcessMemory(parent, reinterpret_cast<const void*>(handoff_address), &g_request, sizeof g_request, &read)
            && read == sizeof g_request) {
            const HANDLE worker = CreateThread(nullptr, 0, helper_worker, nullptr, 0, nullptr);
            if (worker == nullptr) {
                helper_worker(nullptr);
            } else if (WaitForSingleObject(worker, kDumpTimeoutMs) == WAIT_TIMEOUT) {
                // The dump holds the parent's threads suspended, its own wait included: only ending the
                // parent keeps the crash bounded.
                TerminateProcess(parent, g_request.code);
                return 1;
            } else {
                CloseHandle(worker);
            }
        }
        SetEvent(done);
    }
}

// The command line start_helper() builds: "<exe>" <switch> <parent> <request> <done> <handoff>, all hex.
bool parse_helper_command(const wchar_t* line, ULONG64 (&values)[4]) {
    if (*line != L'"') return false;
    line = std::wcschr(line + 1, L'"');
    if (line == nullptr) return false;
    ++line;
    while (*line == L' ') ++line;
    const std::size_t switch_length = std::wcslen(kHelperSwitch);
    if (std::wcsncmp(line, kHelperSwitch, switch_length) != 0 || line[switch_length] != L' ') return false;
    line += switch_length;
    for (ULONG64& value : values) {
        wchar_t* end = nullptr;
        value = std::wcstoull(line, &end, 16);
        if (end == line || value == 0) return false;
        line = end;
    }
    return *line == L'\0';
}

// The helper is caught here, in the library init segment: before main and before the exe's own static
// objects, so no editor code runs in it and no exe has to remember to dispatch to it.
struct HelperGate {
    HelperGate() {
        ULONG64 values[4];
        if (!parse_helper_command(GetCommandLineW(), values)) return;
        ExitProcess(static_cast<UINT>(run_helper(reinterpret_cast<HANDLE>(values[0]), reinterpret_cast<HANDLE>(values[1]),
                                                 reinterpret_cast<HANDLE>(values[2]), values[3])));
    }
};
#pragma warning(disable : 4073)
#pragma init_seg(lib)
HelperGate g_helper_gate;

// `handed` is {parent, request, done}. Only those three handles are inherited, and no std handles: a
// helper holding the parent's stdout pipe would keep a test runner waiting after the parent ended.
HANDLE spawn_helper(const wchar_t* exe, HANDLE (&handed)[3]) {
    wchar_t command[MAX_PATH + 128];
    if (swprintf_s(command, L"\"%s\" %s %llx %llx %llx %llx", exe, kHelperSwitch, reinterpret_cast<ULONG64>(handed[0]),
                   reinterpret_cast<ULONG64>(handed[1]), reinterpret_cast<ULONG64>(handed[2]),
                   reinterpret_cast<ULONG64>(&g_handoff))
        < 0)
        return nullptr;
    SIZE_T attribute_bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attribute_bytes);
    const auto storage = std::make_unique<char[]>(attribute_bytes);
    const auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.get());
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &attribute_bytes)) return nullptr;
    PROCESS_INFORMATION process{};
    bool                started = false;
    if (UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handed, sizeof handed, nullptr, nullptr)) {
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof startup;
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_FORCEOFFFEEDBACK;
        startup.lpAttributeList = attributes;
        started = CreateProcessW(exe, command, nullptr, nullptr, TRUE, EXTENDED_STARTUPINFO_PRESENT | DETACHED_PROCESS, nullptr,
                                 nullptr, &startup.StartupInfo, &process)
                  != FALSE;
    }
    DeleteProcThreadAttributeList(attributes);
    if (!started) return nullptr;
    CloseHandle(process.hThread);
    return process.hProcess;
}

void start_helper() {
    wchar_t exe[MAX_PATH];
    const DWORD exe_length = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (exe_length == 0 || exe_length >= MAX_PATH) return;

    SECURITY_ATTRIBUTES inherited{sizeof inherited, nullptr, TRUE};
    HANDLE handed[3] = {nullptr, CreateEventW(&inherited, FALSE, FALSE, nullptr), CreateEventW(&inherited, FALSE, FALSE, nullptr)};
    const bool duplicated = DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &handed[0],
                                            PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | PROCESS_TERMINATE | SYNCHRONIZE, TRUE, 0)
                            != FALSE;
    const HANDLE helper = duplicated && handed[1] != nullptr && handed[2] != nullptr ? spawn_helper(exe, handed) : nullptr;
    if (handed[0] != nullptr) CloseHandle(handed[0]);
    if (helper == nullptr) {
        if (handed[1] != nullptr) CloseHandle(handed[1]);
        if (handed[2] != nullptr) CloseHandle(handed[2]);
        return;
    }
    // Later children of the editor must not inherit them.
    SetHandleInformation(handed[1], HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(handed[2], HANDLE_FLAG_INHERIT, 0);
    g_helper = {helper, handed[1], handed[2]};
}

bool helper_alive() { return g_helper.process != nullptr && WaitForSingleObject(g_helper.process, 0) == WAIT_TIMEOUT; }

DWORD remaining_ms(ULONGLONG deadline) {
    const ULONGLONG now = GetTickCount64();
    return now < deadline ? static_cast<DWORD>(deadline - now) : 0;
}

DWORD WINAPI dump_in_process(void*) {
    write_report(GetCurrentProcess(), GetCurrentProcessId(), g_handoff, true);
    return 0;
}

// The test mutant crash-dump-in-process: the handler as it was before the helper, dumping itself.
void report_in_process_mutant() {
    const HANDLE worker = CreateThread(nullptr, 256 * 1024, dump_in_process, nullptr, 0, nullptr);
    if (worker == nullptr) return;
    WaitForSingleObject(worker, 60'000);
    CloseHandle(worker);
}

void report_crash(EXCEPTION_POINTERS* exception, DWORD code) {
    const ULONGLONG deadline = GetTickCount64() + kDumpTimeoutMs;
    // A failed new on one thread and a crash on another can overlap; they share g_handoff.
    while (g_handoff_busy.exchange(true)) {
        if (remaining_ms(deadline) == 0) return;
        Sleep(10);
    }
    g_handoff.thread = GetCurrentThreadId();
    g_handoff.code = code;
    g_handoff.exception = reinterpret_cast<ULONG64>(exception);
    g_handoff.exception_address = reinterpret_cast<ULONG64>(exception->ExceptionRecord->ExceptionAddress);
    collect_secrets(g_handoff);
    if (helper_alive()) {
        ResetEvent(g_helper.done);  // set late by an earlier request that timed out
        SetEvent(g_helper.request);
        const HANDLE waits[] = {g_helper.done, g_helper.process};
        if (WaitForMultipleObjects(2, waits, FALSE, remaining_ms(deadline)) != WAIT_OBJECT_0)
            write_report(GetCurrentProcess(), GetCurrentProcessId(), g_handoff, false);
    } else if (perf::mutant("crash-dump-in-process")) {
        report_in_process_mutant();
    } else {
        write_report(GetCurrentProcess(), GetCurrentProcessId(), g_handoff, false);
    }
    g_handoff_busy.store(false);
}

LONG WINAPI on_unhandled(EXCEPTION_POINTERS* exception) {
    if (!g_crash_reported.exchange(true)) report_crash(exception, exception->ExceptionRecord->ExceptionCode);
    return EXCEPTION_EXECUTE_HANDLER;
}

// Abort, a pure call and a failed new have no exception record; raising one gives the dump this
// thread's context. No C++ object may live in this frame, because of __try.
void report_here(DWORD code) {
    __try {
        RaiseException(code, 0, 0, nullptr);
    } __except (report_crash(GetExceptionInformation(), code), EXCEPTION_EXECUTE_HANDLER) {
    }
}

void on_abort(int) {
    if (!g_crash_reported.exchange(true)) report_here(kAbortCode);
}

void on_pure_call() {
    if (!g_crash_reported.exchange(true)) report_here(kPureCallCode);
    TerminateProcess(GetCurrentProcess(), kPureCallCode);
}

// A failed allocation may still be caught and survived, so this reports once and keeps the
// standard behaviour of throwing.
void on_new_failure() {
    if (!g_oom_reported.exchange(true)) report_here(kOutOfMemoryCode);
    throw std::bad_alloc();
}

}  // namespace

std::filesystem::path default_folder() {
    const std::filesystem::path root = app_data_root();
    return root.empty() ? std::filesystem::path() : root / L"crashes";
}

void install(const std::filesystem::path& folder, std::string_view version) {
    if (folder.empty()) return;
    wcsncpy_s(g_handoff.folder, folder.native().c_str(), _TRUNCATE);
    const std::size_t kept = version.size() < sizeof g_handoff.version - 1 ? version.size() : sizeof g_handoff.version - 1;
    std::memcpy(g_handoff.version, version.data(), kept);
    g_handoff.version[kept] = '\0';
    if (perf::mutant("crash-dump-in-process")) load_dbghelp();
    else start_helper();

    SetUnhandledExceptionFilter(on_unhandled);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    std::signal(SIGABRT, on_abort);
    _set_purecall_handler(on_pure_call);
    std::set_new_handler(on_new_failure);
}

// In-process, like the dumps before the helper: the CDN tests that call it run it in a child with a limit.
bool write_test_dump(const std::filesystem::path& path) {
    if (g_write_dump == nullptr) load_dbghelp();
    if (g_write_dump == nullptr) return false;
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    static Handoff report;
    collect_secrets(report);
    DWORD      error = 0;
    const bool written = write_dump(GetCurrentProcess(), GetCurrentProcessId(), file, report, error);
    CloseHandle(file);
    return written;
}

}  // namespace echo::crash

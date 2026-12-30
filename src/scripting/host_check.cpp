#include <echo/scripting/host_check.hpp>
#include <echo/foundation/primitives.hpp>

#include <windows.h>

#include <algorithm>
#include <sstream>
#include <vector>

namespace echo::script {
namespace {

Status refused(std::string message, const std::filesystem::path& dll) {
    Status st;
    st.add({Severity::Blocking, "SCR.EXPORT.HOST_CHECK", std::move(message), echo::path_utf8(dll.filename()), {}});
    return st;
}

std::filesystem::path own_directory() {
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (n < path.size()) {
            path.resize(n);
            return std::filesystem::path(path).parent_path();
        }
        path.resize(path.size() * 2);
    }
}

void append_argument(std::wstring& cmd, const std::wstring& arg) {
    if (!cmd.empty()) cmd += L' ';
    cmd += L'"';
    std::size_t slashes = 0;
    for (const wchar_t ch : arg) {
        if (ch == L'\\') {
            ++slashes;
            continue;
        }
        cmd.append(ch == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        cmd += ch;
    }
    cmd.append(slashes * 2, L'\\');
    cmd += L'"';
}

// The child gets the variables Windows needs to load a DLL and nothing of the editor's.
std::wstring minimal_environment() {
    std::wstring env;
    for (const wchar_t* name : {L"SystemRoot", L"SystemDrive", L"TEMP", L"TMP"}) {
        wchar_t value[1024];
        const DWORD n = GetEnvironmentVariableW(name, value, 1024);
        if (n > 0 && n < 1024) env += std::wstring(name) + L"=" + value + L'\0';
    }
    env += L'\0';
    return env;
}

}  // namespace

Status script_host_check(const std::filesystem::path& dll, std::span<const std::string> node_types,
                         std::chrono::milliseconds timeout) {
    return run_script_check(own_directory() / kScriptCheckExe, dll, node_types, timeout);
}

Status run_script_check(const std::filesystem::path& exe, const std::filesystem::path& dll,
                        std::span<const std::string> node_types, std::chrono::milliseconds timeout) {
    if (!std::filesystem::exists(exe)) return refused(echo::path_utf8(exe) + " is missing; the editor installation is incomplete.", dll);

    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    HANDLE read_end = nullptr, write_end = nullptr;
    if (!CreatePipe(&read_end, &write_end, &inherit, 0)) return refused("could not create the checker's output pipe", dll);
    SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);

    std::wstring cmd;
    append_argument(cmd, exe.wstring());
    append_argument(cmd, exe.parent_path().wstring());
    append_argument(cmd, dll.wstring());
    for (const std::string& t : node_types) append_argument(cmd, std::wstring(t.begin(), t.end()));
    std::wstring env = minimal_environment();

    // Only the pipe is inherited, so another thread's child pipe cannot keep our read open.
    SIZE_T list_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &list_size);
    std::vector<unsigned char> list_storage(list_size);
    const auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(list_storage.data());
    const bool listed = InitializeProcThreadAttributeList(attributes, 1, 0, &list_size) &&
                        UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &write_end,
                                                  sizeof(write_end), nullptr, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdOutput = write_end;
    si.StartupInfo.hStdError = write_end;
    si.lpAttributeList = attributes;
    PROCESS_INFORMATION pi{};
    const BOOL started = listed && CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                                  CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT,
                                                  env.data(), nullptr, &si.StartupInfo, &pi);
    if (listed) DeleteProcThreadAttributeList(attributes);
    CloseHandle(write_end);
    if (!started) {
        CloseHandle(read_end);
        return refused("could not start " + echo::path_utf8(exe) + " (error " + std::to_string(GetLastError()) + ")", dll);
    }

    std::string text;
    bool timed_out = false;
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeout.count());
    char buf[4096];
    for (;;) {
        const bool exited = WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0;
        DWORD available = 0;
        if (!PeekNamedPipe(read_end, nullptr, 0, nullptr, &available, nullptr)) break;
        if (available > 0) {
            DWORD got = 0;
            if (!ReadFile(read_end, buf, std::min<DWORD>(available, sizeof(buf)), &got, nullptr)) break;
            text.append(buf, got);
            continue;
        }
        if (exited) break;
        const ULONGLONG now = GetTickCount64();
        if (now >= deadline) {
            timed_out = true;
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 5000);
            break;
        }
        WaitForSingleObject(pi.hProcess, static_cast<DWORD>(std::min<ULONGLONG>(deadline - now, 20)));
    }
    CloseHandle(read_end);
    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (timed_out) {
        return refused("the host check of " + echo::path_utf8(dll.filename()) + " was killed at the " +
                       std::to_string(timeout.count()) + " ms timeout: the module did not finish binding.", dll);
    }
    std::istringstream lines(text);
    std::string line, first_failure;
    if (exit_code == 0) {
        const std::string pass = "HOST-LOAD " + echo::path_utf8(dll.filename()) + ": PASS";
        while (std::getline(lines, line))
            if (line.rfind(pass, 0) == 0) return {};
        return refused("the host check of " + echo::path_utf8(dll.filename()) + " ended without the checker reporting a pass; "
                       "the module was not checked.", dll);
    }
    while (std::getline(lines, line)) {
        if (line.find("**FAIL**") != std::string::npos || line.rfind("HOST-LOAD", 0) == 0 || line.rfind("usage", 0) == 0) {
            first_failure = line;
            break;
        }
    }
    if (first_failure.empty()) {
        char code[16];
        std::snprintf(code, sizeof code, "0x%08lX", exit_code);
        first_failure = std::string("the checker ended with exit code ") + code + " before reporting (a crash in the module)";
    }
    while (!first_failure.empty() && (first_failure.back() == '\r' || first_failure.back() == ' ')) first_failure.pop_back();
    return refused("the host check of " + echo::path_utf8(dll.filename()) + " failed: " + first_failure, dll);
}

}  // namespace echo::script

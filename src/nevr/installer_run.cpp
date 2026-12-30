// The default LocalSeams (process launch, process scan, the BIN write probe, the pre-elevation signature re-check)
// and the journaled installer run that S4, S5's rollback, rollback() and Repair share (§4.7 M3).
#include "local_internal.hpp"

#include <windows.h>
#include <shellapi.h>
#include <softpub.h>
#include <tlhelp32.h>
#include <wintrust.h>

#include <cwctype>

#include <echo/distribution/play.hpp>

namespace echo::nevr::detail {

namespace {

constexpr DWORD kInstallerTimeoutMs = 15 * 60 * 1000;

struct Handle {
    HANDLE h = nullptr;
    ~Handle() { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); }
};

// CommandLineToArgvW's quoting rules: backslashes double only before a quote.
std::wstring quote_arg(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\"") == std::wstring::npos) return arg;
    std::wstring out = L"\"";
    std::size_t backslashes = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') {
            ++backslashes;
            continue;
        }
        out.append(c == L'"' ? backslashes * 2 + 1 : backslashes, L'\\');
        backslashes = 0;
        out.push_back(c);
    }
    out.append(backslashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

std::wstring joined_args(const std::vector<std::wstring>& args) {
    std::wstring line;
    for (const std::wstring& a : args) {
        if (!line.empty()) line.push_back(L' ');
        line += quote_arg(a);
    }
    return line;
}

Result<RunResult> run_plain(const fs::path& exe, const std::vector<std::wstring>& args) {
    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    Handle read_end, write_end;
    if (!CreatePipe(&read_end.h, &write_end.h, &inherit, 0) || !SetHandleInformation(read_end.h, HANDLE_FLAG_INHERIT, 0)) {
        return std::vector{refusal("INSTALLER.RUN", "could not create the installer's output pipe", path_utf8(exe))};
    }
    std::wstring command = quote_arg(exe.native()) + L" " + joined_args(args);
    STARTUPINFOW startup{};
    startup.cb = sizeof startup;
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = write_end.h;
    startup.hStdError = write_end.h;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                        exe.parent_path().c_str(), &startup, &process)) {
        return std::vector{refusal("INSTALLER.RUN", "could not start the installer (Windows error " + std::to_string(GetLastError()) + ")", path_utf8(exe))};
    }
    Handle process_handle{process.hProcess}, thread_handle{process.hThread};
    CloseHandle(write_end.h);
    write_end.h = nullptr;
    RunResult result;
    char  buffer[4096];
    DWORD got = 0;
    while (ReadFile(read_end.h, buffer, sizeof buffer, &got, nullptr) && got > 0) result.stdout_json.append(buffer, got);
    if (WaitForSingleObject(process.hProcess, kInstallerTimeoutMs) != WAIT_OBJECT_0) {
        return std::vector{refusal("INSTALLER.TIMEOUT", "the installer did not finish within 15 minutes", path_utf8(exe))};
    }
    DWORD code = 0;
    GetExitCodeProcess(process.hProcess, &code);
    result.exit_code = static_cast<int>(code);
    return result;
}

Result<RunResult> run_elevated(const fs::path& exe, const std::vector<std::wstring>& args) {
    const std::wstring parameters = joined_args(args);
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof info;
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    info.lpVerb = L"runas";
    info.lpFile = exe.c_str();
    info.lpParameters = parameters.c_str();
    const std::wstring dir = exe.parent_path().native();
    info.lpDirectory = dir.c_str();
    info.nShow = SW_HIDE;
    if (!ShellExecuteExW(&info) || info.hProcess == nullptr) {
        const DWORD error = GetLastError();
        return std::vector{refusal(error == ERROR_CANCELLED ? "INSTALLER.UAC_DECLINED" : "INSTALLER.RUN",
                                   error == ERROR_CANCELLED ? "the administrator prompt was declined"
                                                            : "could not start the installer elevated (Windows error " + std::to_string(error) + ")",
                                   path_utf8(exe))};
    }
    Handle process{info.hProcess};
    if (WaitForSingleObject(info.hProcess, kInstallerTimeoutMs) != WAIT_OBJECT_0) {
        return std::vector{refusal("INSTALLER.TIMEOUT", "the installer did not finish within 15 minutes", path_utf8(exe))};
    }
    DWORD code = 0;
    GetExitCodeProcess(info.hProcess, &code);
    RunResult result;
    result.exit_code = static_cast<int>(code);
    result.elevated = true;
    return result;
}

bool process_running_default(std::wstring_view name) {
    Handle snapshot{CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)};
    if (snapshot.h == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof entry;
    for (BOOL more = Process32FirstW(snapshot.h, &entry); more; more = Process32NextW(snapshot.h, &entry)) {
        const std::wstring_view exe = entry.szExeFile;
        if (exe.size() != name.size()) continue;
        bool same = true;
        for (std::size_t i = 0; i < exe.size() && same; ++i) same = std::towlower(exe[i]) == std::towlower(name[i]);
        if (same) return true;
    }
    return false;
}

bool dir_writable_default(const fs::path& dir) {
    if (dir.empty()) return false;
    const fs::path probe = dir / (L".echoconstruct-probe-" + std::to_wstring(GetCurrentProcessId()) + L".tmp");
    const HANDLE file = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                    FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    CloseHandle(file);
    return true;
}

Status recheck_signed_default(const fs::path& file) {
    WINTRUST_FILE_INFO file_info{};
    file_info.cbStruct = sizeof file_info;
    file_info.pcwszFilePath = file.c_str();
    WINTRUST_DATA data{};
    data.cbStruct = sizeof data;
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_NONE;
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &file_info;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;   // no network from a local check
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    const LONG verdict = WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data);
    data.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data);
    if (verdict != ERROR_SUCCESS) {
        return refused("INSTALLER.SIGNATURE", "the installer's Authenticode signature did not verify (0x" +
                                                  [&] { char hex[16]; std::snprintf(hex, sizeof hex, "%08lx", static_cast<unsigned long>(verdict)); return std::string(hex); }() + ")",
                       path_utf8(file));
    }
    return {};
}

}  // namespace

LocalSeams with_defaults(LocalSeams seams) {
    if (!seams.run_installer) {
        seams.run_installer = [](const fs::path& exe, const std::vector<std::wstring>& args, bool elevate) -> Result<RunResult> {
            if (dist::test_copy()) return std::vector{refusal("TEST_COPY", dist::kTestCopyRefusal, path_utf8(exe))};
            return elevate ? run_elevated(exe, args) : run_plain(exe, args);
        };
    }
    if (!seams.process_running) seams.process_running = process_running_default;
    if (!seams.dir_writable) seams.dir_writable = dir_writable_default;
    if (!seams.recheck_signed) seams.recheck_signed = recheck_signed_default;
    return seams;
}

InstallerCall run_installer_journaled(Journal& journal, std::string step, const fs::path& installer,
                                      const std::vector<std::wstring>& args, const LocalSeams& seams,
                                      std::string_view expected_sha256) {
    InstallerCall call;
    const bool elevate = !seams.dir_writable(journal.meta().bin_dir);
    const std::string elevated = std::string("elevated=") + (elevate ? "1" : "0");
    Result<std::size_t> row = journal.add({std::move(step), "run", installer, journal.meta().bin_dir, {}, "pending " + elevated});
    if (!row.has_value()) {
        call.status = Status(std::vector<Diagnostic>(row.diagnostics().begin(), row.diagnostics().end()));
        return call;
    }
    call.row = row.value();
    if (elevate) {
        Status recheck = seams.recheck_signed(installer);
        if (recheck.ok() && !expected_sha256.empty() && sha256_or_empty(installer) != expected_sha256) {
            recheck = refused("INSTALLER.CHANGED", "the installer changed after it was verified; nothing was run", path_utf8(installer));
        }
        if (!recheck.ok()) {
            journal.set_result(call.row, "refused " + elevated + ": " + first_message(recheck));
            call.status = recheck;
            return call;
        }
    }
    Result<RunResult> run = seams.run_installer(installer, args, elevate);
    if (!run.has_value()) {
        journal.set_result(call.row, "error " + elevated + ": " + first_message(run));
        call.status = Status(std::vector<Diagnostic>(run.diagnostics().begin(), run.diagnostics().end()));
        return call;
    }
    call.run = run.value();
    call.run.elevated = elevate;
    journal.set_result(call.row, "exit=" + std::to_string(call.run.exit_code) + " " + elevated);
    return call;
}

}  // namespace echo::nevr::detail

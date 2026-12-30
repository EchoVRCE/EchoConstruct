#include <ui/hidden_job.hpp>

#include <echo/foundation/primitives.hpp>
#include <echo/foundation/stream_sinks.hpp>

#include <windows.h>

namespace echo::ui {

HiddenJobRun run_hidden_job(const std::filesystem::path& exe, std::span<const std::wstring> args, const std::filesystem::path& log,
                            std::stop_token stop, std::chrono::milliseconds timeout, const std::function<void()>& poll) {
    const auto add_args = [args](foundation::CommandLine& line) {
        for (const std::wstring& arg : args) line.add(arg);
    };
    return run_hidden_job(exe, add_args, log, std::move(stop), timeout, poll);
}

HiddenJobRun run_hidden_job(const std::filesystem::path& exe, const std::function<void(foundation::CommandLine&)>& add_args,
                            const std::filesystem::path& log, std::stop_token stop, std::chrono::milliseconds timeout,
                            const std::function<void()>& poll) {
    HiddenJobRun run;
    const std::string name = echo::path_utf8(exe.filename());
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    HANDLE out = CreateFileW(log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) {
        run.error = "could not write " + echo::path_utf8(log);
        return run;
    }
    foundation::CommandLine cmd;
    cmd.add(exe);
    add_args(cmd);

    // Closing the job handle kills whatever is still in it, including on an early return below.
    const HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (job == nullptr || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        const DWORD job_error = GetLastError();
        if (job != nullptr) CloseHandle(job);
        CloseHandle(out);
        run.error = "could not create a job for " + name + " (error " + std::to_string(job_error) + ")";
        return run;
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = out;
    si.hStdError = out;
    PROCESS_INFORMATION pi{};
    const BOOL started = CreateProcessW(exe.c_str(), cmd.for_create_process(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW | IDLE_PRIORITY_CLASS | CREATE_SUSPENDED, nullptr, nullptr, &si, &pi);
    const DWORD start_error = GetLastError();
    CloseHandle(out);
    if (!started) {
        CloseHandle(job);
        run.error = "could not start " + echo::path_utf8(exe) + " (error " + std::to_string(start_error) + ")";
        return run;
    }
    // Suspended until it is in the job, so every child it starts is in the job too.
    if (!AssignProcessToJobObject(job, pi.hProcess)) {
        const DWORD assign_error = GetLastError();
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 1000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        CloseHandle(job);
        run.error = "could not put " + name + " in its job (error " + std::to_string(assign_error) + ")";
        return run;
    }
    ResumeThread(pi.hThread);
    constexpr DWORD kPollMs = 100;
    const ULONGLONG deadline = timeout.count() > 0 ? GetTickCount64() + static_cast<ULONGLONG>(timeout.count()) : ~0ull;
    while (!run.finished && !run.stopped && !run.timed_out) {
        run.finished = WaitForSingleObject(pi.hProcess, kPollMs) == WAIT_OBJECT_0;
        if (run.finished) break;
        run.stopped = stop.stop_requested();
        run.timed_out = !run.stopped && GetTickCount64() >= deadline;
        if (poll) poll();
    }
    if (run.finished) {
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        run.exit_code = code;
    } else {
        TerminateJobObject(job, 1);
        WaitForSingleObject(pi.hProcess, 5000);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(job);
    return run;
}

}  // namespace echo::ui

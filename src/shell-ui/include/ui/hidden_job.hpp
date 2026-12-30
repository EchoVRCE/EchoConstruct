#pragma once
// One helper process run the way the editor's background work runs them: no window, idle priority, and in
// a kill-on-close job, so everything it starts ends with it on a stop, a timeout or an early return.
#include <chrono>
#include <filesystem>
#include <functional>
#include <span>
#include <stop_token>
#include <string>

namespace echo::foundation { class CommandLine; }

namespace echo::ui {

struct HiddenJobRun {
    std::string   error;           // it could not be started; empty when it ran
    bool          finished = false;
    bool          stopped = false;     // a stop request ended it
    bool          timed_out = false;
    unsigned long exit_code = 1;
};

// Runs `exe args...` with stdout and stderr in `log`. `poll` runs about every 100 ms while it waits.
// A zero `timeout` waits for as long as it takes.
HiddenJobRun run_hidden_job(const std::filesystem::path& exe, std::span<const std::wstring> args, const std::filesystem::path& log,
                            std::stop_token stop, std::chrono::milliseconds timeout = {}, const std::function<void()>& poll = {});

// The same, with the arguments added by `add_args` to a command line that already holds `exe`, so an id
// argument goes in as a HexKey and is never spelled into a string here (rule E7).
HiddenJobRun run_hidden_job(const std::filesystem::path& exe, const std::function<void(foundation::CommandLine&)>& add_args,
                            const std::filesystem::path& log, std::stop_token stop, std::chrono::milliseconds timeout = {},
                            const std::function<void()>& poll = {});

}  // namespace echo::ui

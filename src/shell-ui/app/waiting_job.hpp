#pragma once
// A Play or Export asked for before it could start. It belongs to the map that was open then.
#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <ui/play_job.hpp>

namespace echo::shell {

struct WaitingJob {
    ui::JobKind              kind;
    std::filesystem::path    output;
    bool                     untested_game_accepted{};
    std::vector<std::string> differences;
    u64                      map{};   // the session's generation when it was asked for
    std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
};

enum class WaitingStep : u8 { Nothing, Wait, Start, OtherMap };

// What to do with the waiting job now. It must not start on OtherMap: that would write another map over its file.
inline WaitingStep next_step(const std::optional<WaitingJob>& job, bool still_busy, u64 open_map) {
    if (!job) return WaitingStep::Nothing;
    if (job->map != open_map) return WaitingStep::OtherMap;
    return still_busy ? WaitingStep::Wait : WaitingStep::Start;
}

}  // namespace echo::shell

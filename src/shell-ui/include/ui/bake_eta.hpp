#pragma once
// A running bake's time left (FB-LT-05): each stage's seconds from the last finished bake of the same scope and
// quality, kept beside the project in <project>.bake_times.tsv. The first bake of a scope is "estimating…".

#include <array>
#include <chrono>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include <ui/bake_job.hpp>

namespace echo::ui {

using StageSeconds = std::array<double, kStageDone>;   // indexed by BakeStage

// The last finished bake's stage seconds, by bake_times_key.
struct StageTimes {
    std::map<std::string, StageSeconds, std::less<>> by_key;
};

// "out_of_date/Final Normal": what a bake does and at which quality; a bake is estimated only from its own key.
std::string bake_times_key(std::string_view scope, std::string_view quality);
// "<project>.bake_times.tsv"; empty for an unsaved map, whose times live only in memory.
std::filesystem::path bake_times_path(const std::filesystem::path& project);
// A missing or unreadable file reads empty, and a malformed row is skipped.
StageTimes load_stage_times(const std::filesystem::path& file);
// Written whole, through a temporary beside it. False with `why` set when the file could not be written.
bool save_stage_times(const std::filesystem::path& file, const StageTimes&, std::string* why);

// Seconds left in a bake `stage_elapsed` seconds into `stage` with `fraction` of it done: the rest of this stage
// and every stage that runs after it, timed as `last` timed them.
double seconds_left(const StageSeconds& last, BakeStage stage, f32 fraction, double stage_elapsed);

// One bake, watched from the UI thread with the stage its status names.
class BakeClock {
public:
    using Clock = std::chrono::steady_clock;

    // An empty key (a bake not started from the Bake controls) is shown as estimating and stores nothing.
    void start(std::string key, Clock::time_point now);
    void observe(std::optional<BakeStage> stage, f32 fraction, Clock::time_point now);
    // Null while there is no finished bake of this key to go by.
    std::optional<double> seconds_left(const StageTimes&, Clock::time_point now) const;
    // How much of the whole bake is done, 0 to 1, over all its stages. It never goes back, and only the end of the bake
    // makes it 1. Without a finished bake to go by, the stages count by what they usually take.
    f32 done_so_far(const StageTimes&, Clock::time_point now);
    double seconds_running(Clock::time_point now) const;
    // A bake that ran to its end stores its stage seconds under its key; a cancelled or failed one leaves `times`
    // as it was. True when `times` changed.
    bool finish(bool completed, Clock::time_point now, StageTimes& times);
    bool running() const { return running_; }

private:
    std::string               key_;
    bool                      running_{};
    std::optional<BakeStage>  stage_;
    Clock::time_point         stage_start_{};
    f32                       fraction_{};
    StageSeconds              took_{};
    Clock::time_point         start_{};
    f32                       done_so_far_{};
};

// "estimating…", "about 40 s left", "about 3 min left", "almost done".
std::string time_left_text(std::optional<double> seconds);
// The value time_left_text shows, so a caller rebuilds its text only when the shown value moves; -1 is estimating.
long long time_left_shown(std::optional<double> seconds);

// --eta-mutant ignore-history: every bake estimates as if none had finished before (must-fail).
void set_eta_mutant(std::string_view arm);

}  // namespace echo::ui

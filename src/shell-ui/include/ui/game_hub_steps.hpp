#pragma once
// The Game page's 8 setup steps, UI-free: which are done and what each has to fix, so the page header, the step
// chips, the agent's game_hub kind and the tests read one function and cannot disagree.
#include <array>
#include <cstddef>
#include <string_view>

#include <echo/document-model/gameplay.hpp>
#include <ui/gamemode_view.hpp>

namespace echo::ui::game_hub {

inline constexpr std::size_t kStepCount = 8;
enum Step : std::size_t { Pick, Basics, TeamsSpawns, Goals, ScoreTime, FlowUi, Logic, ToCheck };

struct StepStatus {
    bool done{};
    u32  to_fix{};
};
struct HubStatus {
    std::array<StepStatus, kStepCount> steps{};
    u32                                done_count{};
    u32                                to_fix_total{};   // the sum of the steps' to_fix: each finding counts once
};

// The step whose card lists a finding with `code`: the first step one of whose code prefixes it starts with, else
// To check.
Step step_of(std::string_view code) noexcept;
// A finding the page asks to fix: Blocking or Warning. Info rows are shown and never counted.
bool needs_fixing(const PreflightFinding&) noexcept;
// Every counted finding of `view.issues` in exactly one step; a step is done when its own rule holds and it has
// nothing to fix.
HubStatus hub_status(const gamemode::GamemodeView& view, const model::gameplay::Gameplay& pieces);

namespace detail {
// Must-fail lever (--game-mutant count-off): a finding outside To check is counted there as well.
void set_count_off_mutant(bool on) noexcept;
}  // namespace detail

}  // namespace echo::ui::game_hub

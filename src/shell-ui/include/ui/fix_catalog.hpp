#pragma once
// The Problems list's pure half (W3-PROBLEMS): one list of every finding the editor holds (preflight, plus the
// import, export and bake jobs' reported issues), the one-click fixes a finding's own words already name (ER-13),
// and the rule for when Play or Export stops to ask. ImGui-free: the panels, the gate and the agent's
// `problems` read all use it, so they list the same rows in the same order.
#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <ui/preflight.hpp>

namespace echo::ui {

// One catalogue row: findings under `key` (an exact code, or a family prefix ending in '.') whose producer set no
// fix get `fix` with `label` as its button text. Every row is a navigation fix: anything that edits the level
// belongs to the producer. Separate from fix_registry.hpp's KnownFix rows: these need the Document to attach.
struct CatalogFix {
    std::string_view key;
    PreflightFix     fix{PreflightFix::None};
    std::string_view label;
    bool             inspect{};   // SelectAndFrame: the Inspector comes forward too
};
std::span<const CatalogFix> catalog_fixes();
// The longest-keyed row matching `code`; null when none does.
const CatalogFix* catalog_fix(std::string_view code);

// The fixes that only take the user somewhere (select and frame, open a graph, open Preferences). They never change
// the level, so they are never part of Fix all safe and never make the list stale.
bool is_navigation_fix(PreflightFix) noexcept;

// preflight() (after attach_registered_fixes) and problem_list both call this. Fills `fix` and `fix_label` only where the
// producer left fix None, never touching a finding that already carries one; a row needing objects or a graph is
// attached only when the finding has a live object (in `doc`) or a graph. Idempotent.
void attach_known_fixes(std::vector<PreflightFinding>&, const model::Document&);

// A reported issue as a finding: the shared wording applied, its object (if any) as the finding's.
PreflightFinding finding_of(Issue);

// The one Problems list: `findings` then `reported`, registered and catalogue fixes attached, grouped Blocking, Warning, Info; within a
// group the source order is kept.
std::vector<PreflightFinding> problem_list(std::vector<PreflightFinding> findings, std::span<const Issue> reported,
                                           const model::Document&);

// Rows per group, indexed by Severity (Info, Warning, Blocking).
std::array<std::size_t, 3> problem_counts(std::span<const PreflightFinding>);

// The rule every Play and Export start follows, in both frames: only a blocking or an acknowledge finding stops the
// start ("Before you go"); warnings let it start, with a toast (UXP-37).
bool start_stops(std::span<const PreflightFinding>);

// When the editor's cached Problems list reruns preflight. A lone edit reruns at once, so a click's result shows on
// the next poll. Never during a gesture (a gizmo or slider drag, a held button, an active field); once when it ends.
// Edits on kStreamFrames or more frames running, with no gesture seen, are a stream: it reruns on its first frames,
// then once after kSettleMs of quiet. A gesture's end and a settle never rerun within kSettleMs of the last run.
struct RecheckPoll {
    bool changed{};   // the inputs differ from the last poll's
    bool stale{};     // they differ from the last run's
    bool gesture{};
    bool force{};     // asked for, or nothing to show yet: runs now
    u64  frame{};
    u64  now_ms{};
};
class RecheckSchedule {
public:
    static constexpr u64 kSettleMs = 250;
    static constexpr u32 kStreamFrames = 3;   // a click and its follow-up a frame later both still show at once
    bool should_run(const RecheckPoll&);

private:
    bool changed_once_{};
    bool ran_once_{};
    bool held_{};          // a gesture was seen since the last run
    u32  streak_{};        // consecutive frames with a change
    u64  last_change_frame_{};
    u64  last_change_ms_{};
    u64  last_run_ms_{};
};

namespace detail {
// W3-PROBLEMS must-fail arms (problems_list_tests --problems-mutant): ClassicGate brings back the classic rule (a
// fixable warning stops the start); Overwrite lets the catalogue replace a producer's fix; EveryEdit makes
// RecheckSchedule rerun on every stale poll.
enum class ProblemsMutant : u8 { None, ClassicGate, Overwrite, EveryEdit };
inline ProblemsMutant g_problems_mutant = ProblemsMutant::None;
}  // namespace detail

}  // namespace echo::ui

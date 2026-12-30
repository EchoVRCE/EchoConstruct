#pragma once

// The bake's face in the shell (BAKE design 5): the toolbar's Bake Lighting button and progress strip,
// the viewport's badge rows, the stale hatch and the bake commands. The BakeController does the work.

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <imgui.h>

#include <echo/foundation/primitives.hpp>
#include <ui/bake_job.hpp>

#include "shell.hpp"

namespace echo::ui {
class EditorController;
}

namespace echo::agent {
struct LightingFitOutcome;
}

namespace echo::shell {

enum class BadgeTone : u8 { Grey, BlueGrey, Amber, Red };

struct BadgeRow {
    BadgeTone               tone{BadgeTone::Grey};
    std::string             text;
    bool                    bake_click{};   // clicking the row runs a Final bake
    std::optional<Severity> issue;          // the row is also an Issues entry, under `code`
    std::string             code;
    std::string             tooltip;        // ui_text key shown on hover, when the row is not a bake click
};

// The viewport's rows, top to bottom (design 5.2), one per part that has something to say: lighting,
// reflections, then players and moving objects. A part that is current at Final quality has no row;
// a failure or a running bake adds one row above them.
std::vector<BadgeRow> badge_rows(const ui::BakeStatus&, bakes::BakeParts parts, const bakes::BakeState& bound, const std::string& notice = {});
// The rows that are also Issues (design 2.3): what an export keeps from the original level, and why.
std::vector<ui::Issue> bake_issues(const std::vector<BadgeRow>&);
std::vector<ui::Issue> bake_issues(Shell&);
// The bake status's unbaked imports, the probe-lit static route; empty with no bake controller or project.
std::span<const ActorId> unbaked_imports(Shell&);

// Why a Bake click would not start a bake now, or empty when it would. `fit_fraction` is the lighting
// fit's progress while one runs.
std::string bake_blocked_reason(bool offered, bool open, bool prewarming, bool job_busy,
                                std::optional<f32> fit_fraction, const ui::BakeStatus&);
// The level's background lighting fit (LightingJob) is running: Bake waits for it, and so do Play and Export.
bool lighting_fit_running();

class UserIntent;
// The one choke point of Solve lighting (slow): "" when it started a solve, else why not (the intent's refusal
// first). The menu, the Light panel and the agent call it; nothing else may.
std::string run_solve_lighting_command(Shell&, const UserIntent&);
// A solve is running, or the job strip's fixture fake stands in for one.
bool lighting_solve_running();
// A job dropped by a level or project switch is still stopping on the GPU.
bool lighting_solve_stopping();
// ui::solve_lighting_blocked for this shell: "" when Solve lighting (slow) can start now.
std::string solve_lighting_blocked_reason(Shell&);
std::string solve_lighting_tooltip(Shell&);
// The open level's Amber notice while it bakes without its own solved lighting; "" when it has it.
std::string lighting_notice(const ui::EditorSession&);
// The last Solve lighting (slow): its state and words, and the serial each start bumps (the agent's lighting_fit job).
agent::LightingFitOutcome lighting_fit_outcome();

void tick_bake(Shell&);   // every frame: keeps the controller, ticks it, sends the hatch to the viewport
bool bake_offered(Shell&);   // this build can bake at least one part; otherwise no Bake button or menu entry
bool bake_available(Shell&);   // a Bake click would start a bake now
std::string bake_unavailable_reason(Shell&);   // why it would not, in plain words; empty when bake_available
bool bake_prewarm_pending(Shell&);   // the stock set is still being read, so Bake is greyed for it
Status request_bake(Shell&, bakes::BakeQuality);   // the refusal when the bake did not start
std::optional<bakes::BakeQuality> last_requested_bake();   // the quality the latest Bake asked for
// The Bake menu's "... objects only" bakes: Final quality, merged into the bound bake (or the game's original one).
// Refused when there is nothing to merge into, or for Selected with nothing selected.
Status request_rebake(Shell&, bakes::RebakeMode, const char* what);
// Every Bake and Export re-checks reflection-probe coverage; the warnings join bake_issues.
// Coverage and Fit run as background jobs (ui::ProbeJob) that tick_bake lands.
void refresh_probe_coverage(Shell&);
// A probe check's warnings, kept with the document they were checked on: another map never shows them.
void set_probe_coverage(Shell&, std::vector<Diagnostic> warnings, u64 document_generation);
bool probe_fit_running();
bool probe_job_running();
// Teardown, before the shell goes: cancels the probe jobs and lighting fits and waits for their workers,
// which read the open level. --light-mutant keep-jobs-at-exit leaves them running.
void shutdown_bake_ui();
bool bake_ui_jobs_alive();
// The job strip's "Cancel bake", "Cancel probe fit" and "Cancel lighting fit", which ec_job cancel shares: false when
// none was running.
bool cancel_bake(Shell&);
void start_waiting_lighting(Shell&);   // every tick: a press of Finish lighting that came a moment too early starts here
bool forget_waiting_lighting();        // false: no such press waited
bool cancel_probe_fit();
bool cancel_lighting_fit();
bool cancel_probe_check();   // the job strip's Cancel probe check: false when no check was running
// The registered "Fit reflection probes" fix (bake_fixes.cpp): runs the fit on the window whose controller is `c`.
Status fit_reflection_probes_fix(ui::EditorController& c);

// Where the selftests' real clicks land: each target's rectangle in the last frame drawn.
struct ClickRect {
    ImVec2 min, max;
    ImVec2 centre() const { return {(min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f}; }
};
struct ProbeClickTargets {
    std::optional<ClickRect> file_menu, file_fit, bake_chevron, popup_fit, probe_cancel, toolbar_export;
    std::optional<ClickRect> file_solve_lighting, file_stop_lighting;
    std::optional<ClickRect> popup_bake, popup_out_of_date, popup_selected, popup_new;   // the chevron's rows
    std::optional<ClickRect> scope_segment[4], scope_bake;                                // indexed by BakeScope
    std::optional<ClickRect> status_bake_needed;
    std::optional<ClickRect> bake_this;   // the Light toolbar's "Bake this", only while it is wholly on the strip
};
ProbeClickTargets& probe_click_targets();
void fit_reflection_probes(Shell&);   // "Fit reflection probes to layout": one undoable edit
void draw_bake_button(Shell&);   // toolbar: Bake Lighting, the quality arrow, and the strip while baking
void draw_bake_badges(Shell&, ImVec2 top_left, float max_width);
// "Show out-of-date lighting" (View menu, the Lighting menu, the viewport entity's show_stale_lighting). Off draws
// no hatch: the out-of-date objects keep their last bake, or are probe-lit when they have none. Saved in the settings.
bool stale_hatch_shown();
void toggle_stale_hatch();
void set_stale_hatch_shown(bool);
// The status bar's "N objects need a bake" while any object is out of date; a click selects and frames them.
void draw_bake_needed_status_item(Shell&);
// That item's click, and the new frame's Lighting chip's: selects the out-of-date objects and frames them.
void select_bake_needed(Shell&);

// The bake chevron's scopes, offered again as the Light toolbar's and the Bake card's segments. Each scope runs
// exactly what its chevron row runs.
enum class BakeScope : u8 { Whole, OutOfDate, Selected, New };
BakeScope   bake_scope();
void        set_bake_scope(BakeScope);
const char* bake_scope_blocked(Shell&, BakeScope);   // why it cannot run now, or nullptr
const char* bake_unavailable_text(Shell&);           // bake_unavailable_reason, cached; nullptr when it can bake
Status      run_bake_scope(Shell&, BakeScope);
// A finished map whose sun lights it white (ui::overbright_blank_sun) says so, with a button that sets the sun right
// and finishes the lighting again. False when the map is not one.
bool        offer_new_brightness(Shell&);
bool        showing_found_lighting(Shell&);   // lighting from the cache is coming on the screen; no run made it just now
// bake_unavailable_text, then bake_scope_blocked: what every Bake control for `scope` is drawn disabled with.
const char* bake_blocked_text(Shell&, BakeScope);
// The running bake's seconds left; null when none runs, or when no earlier one of its kind finished on this PC.
std::optional<double> bake_seconds_left();
f32 bake_done_so_far();   // of the whole running bake, 0 to 1; it never goes back
// How long the last bake of this scope and quality took on this PC; null when there was none. No `level`: the rough one.
std::optional<double> bake_seconds_expected(Shell&, BakeScope, std::optional<bakes::FinalLevel> level);
std::optional<f32>    lighting_fit_fraction();   // of the solve that lighting_fit_running() reports
// The quality preset and its advanced settings, as the chevron menu draws them.
void draw_bake_quality_settings(Shell&);

// Selftests put their own controller in (a fake baker, a scratch cache); null gives the shell its own
// back on the next tick.
void use_bake_controller(Shell&, std::unique_ptr<ui::BakeController>);

// `echo_editor --selftest-blank-bake`: a Blank arena map through File > Bake Lighting (Final), File > Export
// and Play with this build's own baker and bind; `frame` draws one whole shell frame.
struct BlankBakeOptions {
    std::string template_key{"blank_arena"};   // --blank-template <key>
    double      bake_budget_seconds{90.0};     // --blank-bake-budget <s>: the longest a Final bake there may take
    bool        bake_only{};                   // --blank-bake-only: stop after the two timed bakes, before Export and Play
};
int run_blank_bake_selftest(Shell&, const BlankBakeOptions&, const std::function<bool()>& frame);

}  // namespace echo::shell

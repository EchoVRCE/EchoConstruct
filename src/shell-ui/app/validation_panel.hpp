#pragma once
// The editor side of ui::validate (ui/preflight.hpp): the cached findings, their fixes, the Issues panel's
// rows and the gate Play and Export pass through. The findings are recomputed only when the document,
// the graphs, the census, the bake state or the map name changed, or when asked to.
#include <array>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <ui/play_job.hpp>
#include <ui/preflight.hpp>

#include "shell.hpp"

namespace echo::shell {

// Cached per intent, so panels asking for Play and Export in one frame do not rebuild each other's findings.
// Without `force`, a change reruns on ui::RecheckSchedule's terms: a lone edit at once, nothing mid-drag.
// The first check of an opened map takes some frames; until preflight_answered(), no findings doesn't mean no problems.
const std::vector<ui::PreflightFinding>& preflight_findings(Shell&, ui::PreflightIntent, std::string_view map_name, bool force);
bool preflight_answered(const Shell&, ui::PreflightIntent, std::string_view map_name);
// How many times ui::preflight has run (the idle-frame check counts it).
std::size_t preflight_rebuilds();

// One Issues panel row: a preflight finding or a reported issue, worded by the shared table (ui/finding_text.hpp).
struct IssueRow {
    Severity                            severity{};
    std::string                         code;
    std::string                         message;
    std::string                         hint;
    std::vector<std::string>            details;    // details[0] is the producer's own sentence when `retitled`
    std::vector<ActorId>                actors;
    std::string                         go_to;
    bool                                retitled{};
    std::optional<ui::PreflightFinding> fix;        // set when the finding has a fix
    std::string                         fix_label;
    std::optional<ui::PreflightFinding> alt_fix;    // a second fix (ui::as_alt_fix), offered beside `fix`
    std::string                         alt_fix_label;
    std::string                         graph;      // the script graph the finding is about
    u32                                 node{};     // its node (0: the graph only)
    bool                                gone{};     // it names objects and none of them is in the level any more
};
// The Issues panel's rows for `intent`: rebuilt only when the findings or the reported issues change.
const std::vector<IssueRow>& issue_rows(Shell&, ui::PreflightIntent);
// Bumps on every rebuild of either intent's rows.
std::size_t issue_rows_generation();

// The rows a list shows: a severity left out, or a search that is not in the row's text, hides it.
struct IssueFilter {
    std::array<bool, 3> show{true, true, true};   // indexed by Severity: Info, Warning, Blocking
    char                search[128]{};
    bool operator==(const IssueFilter&) const = default;
};
// One list of rows (the Problems drawer, Publish › Checks). Only the rows inside the list's view are laid out
// on screen and drawn; the filter pass and the row heights are redone only when the rows, the filter or the
// width change, into vectors that are reused, so a steady frame allocates nothing.
struct IssueList {
    IssueFilter                filter;
    ui::PreflightIntent        intent{ui::PreflightIntent::Export};
    std::array<std::size_t, 3> counts{};        // every row, by Severity
    std::size_t                safe_fixes{};    // rows whose fix Fix all safe applies
    const std::vector<IssueRow>* rows{};
    std::size_t                generation{~std::size_t{}};
    IssueFilter                filtered_by;
    std::vector<u32>           shown;           // rows passing the filter, in order
    std::array<std::size_t, 3> shown_counts{};  // shown rows, by Severity: each group's header count
    float                      laid_out_w{-1.f};
    std::vector<float>         tops;            // each shown row's top inside the list, then the list's height
};
// Brings the counts and the filter pass up to date; call it before reading `counts` and before drawing.
void prepare_issue_list(Shell&, IssueList&);
// The blocking rows in the Problems drawer's list; recounted only when its rows change.
std::size_t problems_blocking(Shell&);
// The list itself, filling the space left in the window, grouped Blocking, Warnings, Info under headers.
void draw_issue_list(Shell&, IssueList&);
// The Problems body both registrations draw (the drawer "Issues" and Publish › Checks): the summary chips, the
// severity filters and search, the empty states and the list. The two lists keep their own filters and layout but
// share the intent, so they list the same rows in the same order.
void draw_problems(Shell&, IssueList&);
ui::PreflightIntent problems_intent();
void                set_problems_intent(ui::PreflightIntent);
// The status bar's "N problems" (blocking and warnings for the shared intent); nothing while there are none.
// Clicking it opens the Problems list. Counts come from the cached rows: nothing is rebuilt per frame.
void draw_problems_status_item(Shell&);
// Where "Open Problems" goes: Publish › Checks in the new frame, the Problems drawer in classic.
void open_problems_panel();

// What the list drew while counting (the Publish selftest reads it).
struct IssueListProbe {
    std::size_t frames{}, rows_drawn{}, max_rows_in_frame{}, fixes_drawn{}, rows_total{};
};
namespace issue_list_probe {
void           count(bool on);
IssueListProbe counters();
}

// The gate rule of both frames (ui::start_stops): only a blocking or an acknowledge finding opens "Before you go";
// warnings let the job start, with a toast.
bool new_frame_gate_stops(std::span<const ui::PreflightFinding>);
const std::string& publish_mutant();
// A row click: the row's objects when it names any, else its script graph at its node.
void open_issue_row(Shell&, const IssueRow&);

// One fix as one undo step (the spawn fix adds one per spawn point, as the Issues panel's does). A navigation fix
// (ui::is_navigation_fix) changes nothing, so it leaves the cached findings valid.
Status apply_preflight_fix(Shell&, const ui::PreflightFinding&);
// problems_fixes.cpp: the trip a navigation fix's handler asked for, run with the Shell, then forgotten.
void clear_problem_navigation();
void run_problem_navigation(Shell&);
// Every finding's fix, each once, as one undo step. Returns how many were applied.
std::size_t apply_safe_fixes(Shell&, std::vector<ui::PreflightFinding> findings);

// Called by Play and Export after the validator's refusal. True when the job waits for the gate: a blocking or an
// acknowledge finding stands (ui::start_stops), in both frames. Warnings alone let the job start with a toast.
// `resume` starts the job again; that call passes the gate.
bool preflight_holds(Shell&, ui::JobKind, std::string_view map_name, std::function<void()> resume);
// Every frame, outside any window: the gate's modal while one is pending.
void draw_preflight_gate(Shell&);

// The stock census's required components an object of a curated kind lacks; the Issues panel and the agent's
// validate read use the same rule.
std::optional<ui::MissingComponents> census_missing(const model::Actor&);

}  // namespace echo::shell

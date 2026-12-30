// The Problems list's navigation fixes (W3-PROBLEMS): Select and frame, Open the script, Open Preferences. A handler
// sees only the controller, so it does what the controller can (the selection) and leaves the rest of the trip for
// apply_preflight_fix, which runs it with the Shell. An agent's validate.fix gets the selection only.
#include <optional>
#include <string>
#include <vector>

#include <echo/document-model/document.hpp>
#include <ui/fix_catalog.hpp>
#include <ui/fix_registry.hpp>

#include "graph_panel.hpp"
#include "panels.hpp"
#include "prefs_hooks.hpp"
#include "ready_lines.hpp"
#include "validation_panel.hpp"
#include "viewport_tools.hpp"
#include <ui/shell_layout.hpp>

namespace echo::shell {
namespace {

struct Navigation {
    ui::PreflightFix fix{ui::PreflightFix::None};
    bool             inspect{};
    std::string      graph;
    u32              node{};
    std::string_view section;   // of Details
};
std::optional<Navigation> g_pending;

Status refused(std::string code, std::string message, const ui::PreflightFinding& f) {
    return Status(std::vector{Diagnostic{Severity::Blocking, std::move(code), std::move(message), f.code, {}}});
}

Status select_and_frame(ui::EditorController& c, const ui::PreflightFinding& f) {
    std::vector<ActorId> live;
    for (ActorId id : f.actors) {
        if (model::find_actor(c.document(), id)) live.push_back(id);
    }
    if (live.empty()) return refused("PRE.FIX.GONE", "The object is gone; Check again.", f);
    c.select(live, ui::SelectMode::Replace);
    const ui::CatalogFix* row = ui::catalog_fix(f.code);
    g_pending = Navigation{ui::PreflightFix::SelectAndFrame, row && row->inspect};
    return {};
}

Status open_graph_node(ui::EditorController&, const ui::PreflightFinding& f) {
    if (f.graph.empty()) return refused("PRE.FIX.NONE", "This problem names no script to open.", f);
    g_pending = Navigation{ui::PreflightFix::OpenGraphNode, false, f.graph, f.node};
    return {};
}

Status open_game_preferences(ui::EditorController&, const ui::PreflightFinding&) {
    g_pending = Navigation{ui::PreflightFix::OpenPreferences};
    return {};
}

// What to pick is the user's: the fix leads to the place in Details where it is picked.
Status open_choice(ui::EditorController& c, const ui::PreflightFinding& f) {
    ui::PreflightFinding one = f;
    if (one.actors.size() > 1) one.actors.resize(1);   // a choice is made for one object; the next one stays listed
    if (Status selected = select_and_frame(c, one); !selected.ok()) return selected;
    g_pending = Navigation{.fix = ui::PreflightFix::NeedPick, .section = details_section_of(f.code)};
    return {};
}

const ui::FixHandlerRegistration kNeedPick{ui::PreflightFix::NeedPick, open_choice};
const ui::FixHandlerRegistration kSelectAndFrame{ui::PreflightFix::SelectAndFrame, select_and_frame};
const ui::FixHandlerRegistration kOpenGraphNode{ui::PreflightFix::OpenGraphNode, open_graph_node};
const ui::FixHandlerRegistration kOpenPreferences{ui::PreflightFix::OpenPreferences, open_game_preferences};

}  // namespace

void clear_problem_navigation() { g_pending.reset(); }

void run_problem_navigation(Shell& s) {
    if (!g_pending) return;
    const Navigation trip = std::move(*g_pending);
    g_pending.reset();
    switch (trip.fix) {
        case ui::PreflightFix::SelectAndFrame:
            frame_selection(s);
            if (trip.inspect) show_panel("Inspector");
            break;
        case ui::PreflightFix::NeedPick:
            frame_selection(s);
            open_details(s, trip.section);
            break;
        case ui::PreflightFix::OpenGraphNode: graph_panel_focus(trip.graph, trip.node); break;
        case ui::PreflightFix::OpenPreferences: open_preferences(s, PrefSection::Game); break;
        default: break;
    }
}

}  // namespace echo::shell

// Edit > Select (W7-SELECT): Invert, Children, Parent, All in set, New set, and the gizmo's pivot. Each command makes
// the ui-library call the assistant's op or entity makes (ui/view_hide.hpp, ui/scene_groups.hpp).
#include <string>

#include <ui/scene_groups.hpp>
#include <ui/view_hide.hpp>

#include "command_hooks.hpp"
#include "frame_hooks.hpp"
#include "shell.hpp"

namespace echo::shell {
namespace {

std::string needs_level(const Shell& s) { return s.controller.session().is_open() ? std::string() : std::string("Open a level first."); }

std::string needs_selection(const Shell& s, const char* why) {
    if (!s.controller.session().is_open()) return "Open a level first.";
    return s.controller.selection().empty() ? std::string(why) : std::string();
}

// Selects `outcome`, or says `nothing` and keeps the selection when there is nothing to select.
bool select_outcome(Shell& s, const ui::SelectOutcome& outcome, const char* nothing) {
    if (outcome.ids.empty() && nothing != nullptr) {
        toast(s, LogLevel::Info, outcome.hidden + outcome.locked != 0 ? "Those objects are hidden or locked. Show or unlock them in the Scene list first." : nothing);
        return false;
    }
    s.controller.select(outcome.ids, ui::SelectMode::Replace);
    toast(s, LogLevel::Info, ui::select_outcome_text(outcome));
    return true;
}

bool run_inverse(Shell& s) { return select_outcome(s, ui::inverse_selection(s.controller), nullptr); }
bool run_children(Shell& s) { return select_outcome(s, ui::children_of_selection(s.controller), "Nothing is under the selected objects."); }
bool run_parent(Shell& s) { return select_outcome(s, ui::parents_of_selection(s.controller), "The selected objects are at the top of the level."); }

bool run_all_in_set(Shell& s) {
    const std::vector<ActorId> mates = ui::set_mates(s.controller, s.controller.selection().actors());
    return select_outcome(s, ui::selectable_actors(s.controller, mates),
                          "The selected objects are in no folder. More > Put in a new folder makes one.");
}

bool run_new_set(Shell& s) {
    const Result<std::string> made = ui::make_set(s.controller, s.controller.selection().actors());
    if (!made.has_value()) {
        for (const Diagnostic& d : made.diagnostics()) toast(s, LogLevel::Warning, d.message);
        return false;
    }
    toast(s, LogLevel::Info, "Made " + made.value() + " from the selection. Rename it in the Scene list.");
    return true;
}

std::string inverse_unavailable(const Shell& s) { return needs_level(s); }
std::string children_unavailable(const Shell& s) { return needs_selection(s, "Select an object first: this selects what is under it."); }
std::string parent_unavailable(const Shell& s) { return needs_selection(s, "Select an object first: this selects what it is under."); }
std::string all_in_set_unavailable(const Shell& s) { return needs_selection(s, "Select an object that is in a set first."); }
std::string new_set_unavailable(const Shell& s) { return needs_selection(s, "Select the objects for the set first."); }

bool set_pivot(Shell& s, ui::PivotMode mode) {
    ui::set_pivot_mode(s.controller, mode);
    toast(s, LogLevel::Info, "Pivot: " + std::string(ui::kPivotModeNames[static_cast<std::size_t>(mode)].label) + ".");
    return true;
}
bool pivot_is(const Shell& s, ui::PivotMode mode) { return ui::pivot_mode(s.controller) == mode; }

bool run_pivot_last(Shell& s) { return set_pivot(s, ui::PivotMode::LastSelected); }
bool run_pivot_centre(Shell& s) { return set_pivot(s, ui::PivotMode::Centre); }
bool run_pivot_each(Shell& s) { return set_pivot(s, ui::PivotMode::EachOrigin); }
bool run_pivot_bottom(Shell& s) { return set_pivot(s, ui::PivotMode::BottomCentre); }
bool run_pivot_next(Shell& s) {
    return set_pivot(s, static_cast<ui::PivotMode>((static_cast<std::size_t>(ui::pivot_mode(s.controller)) + 1) % ui::kPivotModeCount));
}
bool pivot_last_on(const Shell& s) { return pivot_is(s, ui::PivotMode::LastSelected); }
bool pivot_centre_on(const Shell& s) { return pivot_is(s, ui::PivotMode::Centre); }
bool pivot_each_on(const Shell& s) { return pivot_is(s, ui::PivotMode::EachOrigin); }
bool pivot_bottom_on(const Shell& s) { return pivot_is(s, ui::PivotMode::BottomCentre); }

// Read by the tests: id, menu, label, shortcut and parity are literals.
const ExtCommandRegistration kSelectInverse{{"select.inverse", "Edit/Select", "Invert selection", "Ctrl+I", "op:select.inverse",
                                             run_inverse, inverse_unavailable, nullptr}};
const ExtCommandRegistration kSelectChildren{{"select.children", "Edit/Select", "Select children", "", "op:select.children",
                                              run_children, children_unavailable, nullptr}};
const ExtCommandRegistration kSelectParent{{"select.parent", "Edit/Select", "Select parent", "", "op:select.parent",
                                            run_parent, parent_unavailable, nullptr}};
const ExtCommandRegistration kSelectAllInSet{{"select.all_in_set", "Edit/Select", "Select all in set", "", "kind:set",
                                              run_all_in_set, all_in_set_unavailable, nullptr}};
const ExtCommandRegistration kNewSet{{"select.new_set", "Edit/Select", "Put in a new folder", "", "kind:set",
                                      run_new_set, new_set_unavailable, nullptr}};
const ExtCommandRegistration kPivotLast{{"pivot.last", "Edit", "Pivot: last selected", "", "kind:selection",
                                         run_pivot_last, needs_level, pivot_last_on}};
const ExtCommandRegistration kPivotCentre{{"pivot.centre", "Edit", "Pivot: selection centre", "", "kind:selection",
                                           run_pivot_centre, needs_level, pivot_centre_on}};
const ExtCommandRegistration kPivotEach{{"pivot.each", "Edit", "Pivot: each object's own origin", "", "kind:selection",
                                         run_pivot_each, needs_level, pivot_each_on}};
const ExtCommandRegistration kPivotBottom{{"pivot.bottom", "Edit", "Pivot: bottom centre", "", "kind:selection",
                                           run_pivot_bottom, needs_level, pivot_bottom_on}};
const ExtCommandRegistration kPivotNext{{"pivot.next", "Edit", "Next pivot", "Alt+P", "kind:selection",
                                         run_pivot_next, needs_level, nullptr}};

}  // namespace
}  // namespace echo::shell

#pragma once
// PREFABS (PREFABS_DESIGN_v2 §5.4): Make it move ▸ on a selection and the Library's Prefabs tab. Both apply a prefab
// through apply_prefab, the engine the agent's prefab.apply op runs.
#include <span>
#include <string>
#include <vector>

#include <echo/foundation/primitives.hpp>
#include <ui/prefabs.hpp>

namespace echo::shell {

struct Shell;

struct MakeIntoRow {
    u16               prefab{};   // index into prefab_library()->prefabs
    ui::PrefabRefusal refusal{};  // the first refusing target's
    ActorId           first_refused{};
    std::string       reason;     // prefab_refusal_text for that target; empty when refusal is None
};

// One row per prefab for these targets, rebuilt only when the targets (as a set), the document or the graph store
// change; steady frames allocate nothing. Empty when the library did not load.
const std::vector<MakeIntoRow>& make_into_rows(ui::EditorController&, std::span<const ActorId> targets);

// The menu's and the tab's choose: one undo step, a toast with the result, and the Animated mover card brought
// into view when the prefab builds a graph. False on a refusal (nothing written).
bool make_into(Shell&, const ui::Prefab&, std::span<const ActorId> targets);

// A back and forth path between the object's place and a point 3 m along x (a Slide keeps its two points and its time).
// On a path mover it brings the Movement card, which holds the points, into view.
void make_path(Shell&, ActorId);
// Once a frame: moves the object ui::g_show_path_request asked for along its path, in the view only.
void tick_shown_path(Shell&);

void draw_make_into_menu(Shell&, std::span<const ActorId> targets);
void draw_prefab_tab(Shell&);

}  // namespace echo::shell

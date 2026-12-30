#pragma once
// Copies in place, and dragging what is picked by its own body in the map. Alt while a drag starts moves copies.

#include <imgui.h>

namespace echo::shell {

struct Shell;

// Picks the frame of each picked sliding door too, before a copy or a cut.
void pick_door_frames(Shell&);

// The copies of an Alt-drag, open until the drag ends, so copying and moving are one undo step.
bool make_drag_copies(Shell&);
void keep_drag_copies();
void drop_drag_copies(Shell&);
bool drag_copies_open();

// A left press on something already picked, dragged past a click, moves the whole selection. `press` is a press this
// frame that no handle took. True while the press is this drag's, so it draws no box.
bool run_selection_drag(Shell&, ImVec2 origin, ImVec2 image, bool press);
bool selection_drag_armed();
bool cancel_selection_drag(Shell&);   // false when none runs

}  // namespace echo::shell

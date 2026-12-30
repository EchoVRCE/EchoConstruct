#pragma once

#include <filesystem>

#include <echo/foundation/primitives.hpp>

namespace echo::shell {

struct Shell;

// Puts the camera inside the open map, where players are, looking toward the other goal or team, or in a
// social map as a player at a spawn point does. False when the map
// has no spawn points or goals, or every place tried is inside something: the camera then stays as it was. A map with no
// walls yet is seen from a corner and above.
bool look_into_map(Shell&);

// The new layout's floor grid. A map with no walls yet opens with it, lying on its floor; inside a finished level it
// would cut through the rooms, so it is off there until asked for.
void lay_grid(Shell&);   // for the map that was just opened
bool grid_shown();
f32  grid_height();      // world metres
void show_grid(Shell&, bool on);

// The view each map was last left at, kept in `file` between starts. Until this is called (self-tests never do) no
// view is kept.
void keep_last_views(std::filesystem::path file);
void note_view(Shell&);        // each frame the map is drawn
void leave_view();             // the map that was drawn is gone, or the editor closes
bool return_to_view(Shell&);   // false when the open map has no kept view

}  // namespace echo::shell

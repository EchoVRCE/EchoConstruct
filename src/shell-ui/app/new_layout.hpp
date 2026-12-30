#pragma once
// What the new layout (shell_layout.hpp) puts round the fixed panels, and where the old panels' jobs went.
#include <string_view>

#include <imgui.h>

#include <echo/foundation/primitives.hpp>

namespace echo::shell {

struct Shell;
enum class Command : u8;

// title_row.cpp
void draw_title_row(Shell&);    // File, Save, Undo, Redo, the open pages, search, Play, Export
void draw_status_row(Shell&);   // one hint, the running job, the problem count

// view_menus.cpp: Camera and View options in the top right corner of the map's view at `min` to `max`.
void draw_view_menus(Shell&, ImVec2 min, ImVec2 max);
// Says so over the map while it is drawn in a way the game doesn't draw it.
void follow_view_banner(Shell&);

// viewport_panel.cpp: the map's view, drawn into the current child window.
void draw_map_view(Shell&);
// app_main.cpp: makes the texture the map is drawn into, so the first frame that asks for it already shows the map.
void ready_viewport_texture(Shell&);

// layout_homes.cpp
// For whatever opens an old window: notes where its job is in the new layout. False in the old layout.
bool ask_new_home(std::string_view panel);
void follow_asked_home(Shell&);   // every frame: goes there
// Commands that lead somewhere else in the new layout. False: run it as before.
bool run_in_new_layout(Shell&, Command);

}  // namespace echo::shell

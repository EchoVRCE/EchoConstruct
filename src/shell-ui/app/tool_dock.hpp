#pragma once
// The dock space between the bar and the status row. The map, or the page in front of it, is its fixed middle; Scene,
// Details, the Library and the tool windows dock round it.

#include <string_view>

#include <imgui.h>
#include <imgui_internal.h>

namespace echo::shell::tool_dock {

inline constexpr ImGuiID kBody = 0x700D0C4C;   // fixed: the ini file names it

// workspace_host.cpp
ImRect map_rect();        // where the map, or the page in front of it, was drawn last
bool   page_in_front();   // Scene, Details and the Library belong to the map and wait behind it

// tool_windows.cpp
const char* window_name(std::string_view id);
void        fit_columns(const ImGuiDockNode& middle);   // before the dock space is drawn: each group of windows beside the map has its own width
bool        still_drawn(std::string_view id);     // open, or closing while a typed value arrives
void        bring_forward(std::string_view id);   // opens it, or shows it in front; the keys stay where they are
bool        map_has_keys();                       // they go to the map or to one of its panels, not to a tool window
void        adopt_old_dock();                     // what an earlier version docked beside the map goes to its right

}  // namespace echo::shell::tool_dock

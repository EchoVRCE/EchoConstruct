#pragma once

#include <cstddef>

#include <ui/scene_groups.hpp>

#include "shell.hpp"

namespace echo::shell {

// Every frame the viewport draws: mirrors its camera for the agent, takes the agent's jump, and with the
// viewport focused or hovered, Ctrl+1..9 saves the view and 1..9 goes back to it.
void tick_viewport_bookmarks(Shell&, bool viewport_has_focus);
void bookmark_view(Shell&, std::size_t slot);    // slot 0..8 is bookmark 1..9
void go_to_bookmark(Shell&, std::size_t slot);
ui::CameraPose viewport_pose(const Shell&);
void draw_camera_bookmarks_menu(Shell&);         // View > Camera bookmarks

}  // namespace echo::shell

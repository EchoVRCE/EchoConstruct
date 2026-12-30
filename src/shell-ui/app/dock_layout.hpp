#pragma once

#include <vector>

#include <cstdint>
#include <string>
#include <string_view>

#include "shell.hpp"
#include "ui_mode.hpp"

namespace echo::shell {

// Menu bar, toolbar, status bar, the dockspace and every panel, for one ImGui frame.
void draw_shell(Shell&);

// The View menu's panel list: each registered panel's window title and its open flag.
struct PanelToggle {
    const char* title;
    bool*       open;
};
std::vector<PanelToggle> panel_toggles();
// A panel window title is "<icon>  <label>###<id>": "###" keeps the dock slot independent of the label.
std::string      panel_window_title(std::string_view icon, std::string_view label, std::string_view id);
std::string_view panel_id(std::string_view window_title);

// The new frame (UI_DESIGN §4.1): top_bar.cpp, mode_toolbars.cpp and drawer_strip.cpp draw it around the dockspace.
void draw_top_bar(Shell&);
void draw_mode_toolbar(Shell&);
void draw_drawer_strip(Shell&);
bool is_drawer_panel(std::string_view id);   // docked into the Bottom node by the new frame's default layout

// The open panel's tab is the one its dock node shows (or it floats and is visible).
bool panel_tab_showing(std::string_view id);
// Replaces a panel's mode membership (ui_mode.hpp); the new frame's density and the selftest's mutants use it.
void set_panel_modes(std::string_view id, ModeMask modes, ModeMask focus_in);
// Opens the panel as a floating window: the Home page shows no dockspace, so a docked panel would stay hidden.
void show_panel_floating(std::string_view id);

// The last frame's chrome (top bar, mode toolbar, status bar, drawer strip): its cost, and its heap allocations
// while counting is on.
struct ChromeCost {
    double        ms{};
    std::uint64_t allocations{};
};

}  // namespace echo::shell

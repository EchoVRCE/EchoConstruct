#pragma once
#include <cstddef>

#include <imgui_internal.h>

#include <echo/foundation/primitives.hpp>

namespace echo::shell {

struct Shell;

// What the viewport shows with no level open: the Home page (home_page.cpp), the same in both layouts.
void draw_home(Shell&);
// The "+ Add" button at the bottom left of the viewport image `vp`.
void draw_viewport_add_button(Shell&, ImRect vp);
// The camera controls hint over the viewport image `vp`.
void draw_camera_hint(Shell&, ImRect vp);

// The Home page's actions: its buttons run these, and the menu selftest runs them the same way.
// NewMap... to StartWithKits are W2-HOME's: Continue reopens the latest map that is still on disk; StartGameMode and
// StartWithKits start a map, then open the Game page or the Content panel's kits on it.
enum class HomeAction : u8 { NewMap, OpenProject, ImportModel, CancelImport, OpenRecent, ClearRecent, GettingStarted, Preferences, SetUp,
                             NewMapBlank, NewMapCopyLevel, NewMapCopyMap, Continue, StartGameMode, StartWithKits };
void run_home_action(Shell&, HomeAction, std::size_t recent = 0);
void follow_home(Shell&);   // every frame

inline bool g_mutant_home_swaps_open = false;   // must-fail: Home's Open project runs New map instead
inline bool g_mutant_home_chrome_shown = false;  // must-fail (--home-mutant chrome-shown): Home draws the drawer strip

}  // namespace echo::shell

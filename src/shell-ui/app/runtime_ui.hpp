#pragma once
// EVR-Runtime's one home: an item of Settings > Game. The runtime itself is ui::runtime_manager.

#include <functional>
#include <string>

namespace echo::shell {

struct Shell;

// Asks whether to use an EVR-Runtime that is no official release. A yes is kept for exactly this build; then `then` runs.
void ask_own_runtime(Shell&, const std::string& own_build, std::function<void(Shell&)> then);
// Play can't start with what is installed: says `why`, and offers the installer and the page with the releases.
void ask_for_runtime(Shell&, const std::string& why);
void draw_scripts_need_runtime(Shell&);   // Export: what everyone who plays a map with scripts needs, and whether this game has it
void tick_runtime(Shell&);           // every frame: looks at a newly chosen game folder and asks the user what is due
void draw_runtime_details(Shell&);    // the item, opened
void open_runtime_setting(Shell&);    // settings_window.cpp: Settings, with the item open and in view

}  // namespace echo::shell

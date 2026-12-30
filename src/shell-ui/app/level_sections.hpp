#pragma once
#include <string>

#include "shell.hpp"

namespace echo::shell {

namespace level_rules {
struct RulesUi;
}

// level_sections.cpp: the Level & Rules panel's level sections.
void draw_name(Shell&, float label_w);
void draw_parent(Shell&, float label_w);
void draw_host(Shell&, level_rules::RulesUi&, float label_w);
void draw_backdrop(Shell&);
void draw_engine_limits(Shell&, float label_w);
void draw_inherited(Shell&);

// The map name the Name row commits: "" when renamed (an empty name goes back to the default), else why not.
std::string rename_level(Shell&, const std::string& typed);
// The top bar's level button: shows Level (Level & Rules in classic) scrolled to the map name.
void open_level_name(Shell&);

}  // namespace echo::shell

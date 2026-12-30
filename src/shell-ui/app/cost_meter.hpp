#pragma once
// W2 seam (W2-COST): the map cost chip and window (WAVE2_DESIGN §3.2). Append only.
#include <optional>
#include <string>

#include <ui/map_cost.hpp>

namespace echo::shell {
struct Shell;

void draw_cost_chip(Shell&);   // status bar item; never blocks; draws nothing with no level open
void draw_cost_window(Shell&);   // Map cost, while it is open
struct CostShare {
    std::string text;      // "PC fits  ·  Quest too heavy"; empty until it is measured
    std::string numbers;   // "\nPC 44%\nQuest 112%: ...", for the hover text
    bool        heavy{};   // more than fits
};
CostShare cost_share(bool quest);
void tick_map_cost(Shell&);    // every frame: measures the map again after edits; draw_cost_chip does it too
using ui::busiest_quest_spot;
using ui::quest_fit_now;
}  // namespace echo::shell

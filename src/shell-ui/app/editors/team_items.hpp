#pragma once

#include <ui/inspect.hpp>

namespace echo::ui::inspect {

// teamid on goal and disc rows. 0 and 1 are the game's team indices: the spawn-id law's team (id / 100,
// the spawn-id law) and the goal script's tint (team index 1 orange, others blue). 65535 is no team: every stock
// disc and one lobby_b_arena goal hold it. No stock flag or goal row holds any other value.
inline constexpr EnumItem kTeamItems[] = {
    {0, "Blue", "Team index 0."},
    {1, "Orange", "Team index 1."},
    {0xFFFF, "No team", "Belongs to neither team (stored as 65535)."},
};

}  // namespace echo::ui::inspect

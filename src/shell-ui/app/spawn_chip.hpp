#pragma once
#include <span>

#include <echo/document-model/gameplay.hpp>
#include <imgui.h>

namespace echo::shell {

struct Shell;

// The Gamemode viewport's "Blue: 3 spawns · Orange: 3 spawns". A click selects that team's spawns; a team with
// none opens the Gamemode setup, where spawns are added.
void draw_spawn_chip(Shell&, ImVec2 at);
// The team's spawn points, recounted only when the level changes.
std::span<const ActorId> team_spawns(const Shell&, model::gameplay::Team);
void select_team_spawns(Shell&, model::gameplay::Team);

}  // namespace echo::shell

#pragma once
// The game's coarser detail levels carry smooth normals over flat faces, which look puffy up close. This gives such a level
// the hard edges its finest level shows, for the static merge (static_merge.cpp).
#include <span>

#include "joined_model.hpp"

namespace echo::quest {

struct LevelDraw {
    u32       mesh_row{}, draw{};
    DrawMesh* mesh{};
};
// Splits and turns the vertices of `coarse` where their normals smooth over an edge that is hard in `finest`. Adds vertices,
// never triangles. Every draw must have a draw_state; a level without normals stays as it is.
void harden_edges(const SourceModel&, std::span<const LevelDraw> finest, std::span<const LevelDraw> coarse);

}  // namespace echo::quest

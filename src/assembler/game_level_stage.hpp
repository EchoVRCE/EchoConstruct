#pragma once

#include <span>
#include <vector>

#include <echo/assembler/package.hpp>
#include <echo/document-model/carried.hpp>

namespace echo {

// GLR: the level's CGameLevelResource is written by codecs::emit_game_level_shapes alone, from the shape set
// and the carried stock file as its stored input. Returns the types it wrote (or refused), whose carried
// copies emit_carried must then skip; empty when the level carries no CGameLevelResource.
std::vector<ResourceTypeHash> emit_game_level(std::span<const model::CarriedBlob>, AssembleCtx&);

}  // namespace echo

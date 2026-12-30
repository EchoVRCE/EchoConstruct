#pragma once

// Visibility derivation (X6): the level's PVS and occluder table follow the placements. See
// stages.hpp `emit_visibility`.

#include <memory>

#include <echo/assembler/package.hpp>

namespace echo {

std::unique_ptr<AssemblerStage> make_visibility_stage();

}  // namespace echo

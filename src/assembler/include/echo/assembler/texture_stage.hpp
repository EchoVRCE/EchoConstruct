#pragma once

// The texture stage. Sibling of `mesh_stage.hpp`; see that header for why a stage lives in its own
// file. This one IS wired into `wave1_stages()`, alongside the mesh stage.

#include <memory>

#include <echo_contracts.hpp>

namespace echo {

std::unique_ptr<AssemblerStage> make_texture_stage();

}  // namespace echo

#pragma once

#include <memory>

#include <echo/assembler/placement.hpp>

namespace echo {

std::unique_ptr<AssemblerStage> make_placement_stage();

}  // namespace echo

#pragma once

// The prologue guards in two groups. The core group (FileExists, FileOpen, CncaGameSpace::Load, the
// script funnel) must match or nothing is patched. The D2c group is separate because nevr detours
// IndexLookup itself once any plugin registers an asset: a foreign patch on a D2c site
// turns off only the level-scoped overrides, logged per site, and the core hooks still install.

#include <cstdint>
#include <string>
#include <vector>

#include "prologue_guard.hpp"

namespace echo::maploader {

struct GuardGroups {
    bool                              core = false;
    bool                              d2c = false;
    std::vector<loader::GuardFailure> failures;       // both groups
    std::vector<std::string>          d2c_refusals;   // "loader.d2c.refused site=0xFA1FE0 foreign_patch=E9..." per D2c failure
};

GuardGroups verify_guard_groups(const loader::ByteSource& image);

// The file name of the module whose code a detour's jmp ends in. A MinHook relay (an absolute jmp in a
// page MinHook allocated itself, in no module) is followed to the detour it jumps to, a few hops at most.
std::string detour_owner(std::uintptr_t landing);

// The RefusedLoadedLate line when every core site that differs is another module's 5-byte detour, naming
// each site and module and closing with LoaderHost::early_advice. Empty when any core site differs for another
// reason: loading earlier would not cure that one.
std::string loaded_late_refusal(const loader::ByteSource& image, std::uintptr_t image_base, std::string_view early_advice);

}  // namespace echo::maploader

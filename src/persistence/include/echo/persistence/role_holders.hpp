#pragma once

#include <echo/persistence/mode_checklist.hpp>

namespace echo::persist {

// For each of `kits`, every role its selectors define, required by a checklist row or not, with the level's holders of
// each (the level is counted once for all of them): what a need that asks whether the level holds a role reads.
// counted_roles stays the required subset, because Missing-only placement fills a role up to its required min. A role the checklist counts by identity (the kit's disc member is
// "the disc", which ARENA.DISC counts) is held by that identity in both, never by its table. A role with no require
// row has min 0.
std::vector<std::vector<RoleCount>> held_roles(const ModeChecklist&, std::span<const std::string_view> kits, const model::Document&,
                                               std::span<const kits::CarriedSourceRow> carried);

}  // namespace echo::persist

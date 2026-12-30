#pragma once
// The load-list extension hook (K6; FS_SEAMS1.md §8). extend_load_list treats each
// value as a candidate asset under the same filters as an actor field value (not 0/~0, not already listed,
// not held by the level as opened, named as a file by some stock list, not provided by the parent).
#include <vector>

#include <echo_contracts.hpp>

namespace echo::importers {

// 64-bit values outside actor component fields that name assets the map must load: script assets,
// bullet resources, gun meshes in model::Actor::scene_rows. Deterministic; O(document).
std::vector<u64> load_list_seed_values(const model::Document&);

}  // namespace echo::importers

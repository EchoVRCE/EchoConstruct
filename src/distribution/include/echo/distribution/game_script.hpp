#pragma once

// A map names the game's own scripts instead of carrying them (docs/formats/map_scripts.md). Shared by the editor's
// writer and the map loader; standard library only, like kfclvl_format.hpp.

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/foundation/level_hash_sites.hpp>
#include <echo/foundation/rad_fold.hpp>

namespace echo::kfclvl {

struct GameScript {
    std::uint64_t    asset{};
    std::uint32_t    size{};
    std::string_view sha256;
};

// Every script DLL of the game, sorted by asset (tools/gen_game_scripts.py).
inline constexpr GameScript kGameScripts[] = {
#include "../../../game_scripts.inc"
};

inline const GameScript* find_game_script(std::span<const GameScript> scripts, std::uint64_t asset) noexcept {
    const auto it = std::lower_bound(scripts.begin(), scripts.end(), asset,
                                     [](const GameScript& s, std::uint64_t a) { return s.asset < a; });
    return it != scripts.end() && it->asset == asset ? &*it : nullptr;
}

// One "level_from" entry: wherever the game's script names level `from`, the map's copy names `to`.
struct LevelRename {
    std::string from;
    std::string to;
    bool operator==(const LevelRename&) const = default;
};
inline constexpr std::size_t kMaxLevelRenames = 32;

// Returns why the script can't be changed (it is then untouched), or null.
inline const char* rename_levels(std::vector<std::uint8_t>& dll, std::span<const LevelRename> renames) {
    std::vector<level_hash::Change> changes;
    for (const LevelRename& r : renames) changes.push_back({rad_fold(kRadFoldSeed, r.from), rad_fold(kRadFoldSeed, r.to)});
    return level_hash::point_at_levels(dll, changes);
}

}  // namespace echo::kfclvl

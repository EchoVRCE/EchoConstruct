#pragma once
// What a whole exported Quest map weighs, all its levels together, beside the heaviest stock Quest level. Only its
// memory decides whether the map fits. The other totals cost little for what is out of sight, so they are information; the
// frame rate depends on the busiest spot.
#include <string>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::quest {

struct QuestMapWeight {
    u64         memory{}, memory_limit{};            // bytes of textures, reflections and models; a shared texture counts once
    u64         mesh_memory{};                       // the models' part of `memory`; the export only reduces textures
    std::string limit_level;                         // the stock level that sets the limit
    bool        keeps_full_size{};                   // the project's Keep full size textures
    std::vector<std::string> heaviest_textures;      // at most 3

    u64         triangles{}, mesh_parts{}, objects{};   // of the whole map, all rooms together
    u64         stock_triangles{}, stock_mesh_parts{}, stock_objects{};
    u32         spot_draws{};       // static objects in the level with the busiest spot
    u64         spot_triangles{};
    u64         package_bytes{};    // the levels' files, before the map file compresses them

    bool fits() const noexcept { return memory <= memory_limit; }
};

}  // namespace echo::quest

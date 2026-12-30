#pragma once

// Splits a stock level's collision into what each static prop owns and what stays world-fixed
// (codecs/collision_model.hpp). The export re-derives the three files from that split.

#include <filesystem>
#include <span>
#include <utility>

#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/tables.hpp>

namespace echo::importers {

struct CollisionImportStats {
    std::size_t props_with_render_mesh{};
    std::size_t geoms{}, geoms_owned{}, geoms_on_several_props{};
    std::size_t bvh_triangles{}, bvh_triangles_owned{};
    std::size_t bodies{}, bodies_not_at_origin{};
    std::size_t physics_triangles{}, physics_on_geom{}, physics_on_owned_geom{};
    std::size_t physics_facing_same{}, physics_facing_opposite{};
    std::size_t physics_on_owned_by_corners{};   // the normal ray missed; all three corners are one prop's vertices
};

struct CollisionModels {
    model::OpaqueBody    bvh, material_types, physics;
    CollisionImportStats stats;
};

// `tables` supplies each actor's CStaticInstanceModelCR asset. Its render mesh is read from
// `corpus_root` (CGInstancedModelResourceWin10 + GPU sidecar) and placed by the actor transform.
Result<CollisionModels> model_collision(
    std::span<const u8> bvh, std::span<const u8> material_types, std::span<const u8> physics,
    const codecs::ActorTable& actors,
    std::span<const std::pair<const codecs::CrEmitter*, codecs::CrTable>> tables,
    const std::filesystem::path& corpus_root);

}  // namespace echo::importers

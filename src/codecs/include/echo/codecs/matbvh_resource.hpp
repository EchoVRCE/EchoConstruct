#pragma once

// CMaterialTypesBVHResourceWin10 -- the surface material of each static-raycast triangle.
//
// On disk: one 56-byte CTable descriptor (size = 16n at +8, flags = 1 at +28, grow = 32 at +32,
// capacity = count = n at +40/+48, the rest zero), 8 zero bytes, then n 16-byte entries
// {u64 key, u64 CSymbol64 material} in strictly ascending key order. The key is the CBVH triangle's
// (geomID << 32 | primID). `CMaterialTypesBVHResource::Attach` -> InspectTable<CMap<u64, CSymbol64>>
// [libr15 27554060]; the header constants and the ordering hold on 32/32 levels.
//
// Not every CBVH triangle has an entry: on 6 of 26 levels the last 4-25 geomIDs (72-1,282 triangles)
// have none, and the lookup then fails. kUnsetMaterialType (~0) is an entry whose value is unset,
// which is a different state from no entry.

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::codecs {

inline constexpr u64 kUnsetMaterialType = ~0ull;

struct MaterialTypeEntry {
    u32 geom_id{};
    u32 prim_id{};
    u64 material{kUnsetMaterialType};
};

struct MaterialTypesResource {
    std::vector<MaterialTypeEntry> entries;   // ascending (geom_id, prim_id), no duplicates
};

Result<MaterialTypesResource> decode_material_types_resource(std::span<const u8>);

// Refuses entries out of key order or duplicated: the engine binary-searches this table.
Result<std::vector<u8>> encode_material_types_resource(const MaterialTypesResource&);

// Sorts by key; refuses a duplicated key, since two materials for one triangle has no encoding.
Result<MaterialTypesResource> build_material_types(std::vector<MaterialTypeEntry> entries);

// The surface types shipped levels use, the most common first: "" (unset, rad_hash("") == ~0, 63% of
// collision triangles), plastic_default, metal_default, metal_env_goal_post
// The surface selects impact effects and sound.
struct SurfaceType {
    std::string_view name;
    u64              symbol;   // rad_hash(name)
};
std::span<const SurfaceType> stock_surface_types();

std::optional<u64> material_type_of(const MaterialTypesResource&, u32 geom_id, u32 prim_id);

}  // namespace echo::codecs

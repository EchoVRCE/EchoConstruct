#pragma once
// Fewer collision triangles for the same shape. Edge-adjacent triangles that lie in one plane
// and carry the same key (material word and collision flags) are grouped into a region; each region's outline,
// holes included, is triangulated again. Outline vertices that lie on a straight run are dropped only when every
// region using them drops them too, so neighbouring regions keep matching edges and no T-junction opens.
#include <array>
#include <span>
#include <vector>
#include <echo_contracts.hpp>

namespace echo::codecs {

inline constexpr f32 kCoplanarCos = 0.99996192f;      // cos 0.5 degrees between a triangle and its region's plane
inline constexpr f32 kCoplanarDistance = 0.0005f;     // and each of its corners within half a millimetre of that plane

struct CoplanarMergeOptions {
    f32 normal_cos = kCoplanarCos;
    f32 plane_distance = kCoplanarDistance;
};

struct MergedTriangles {
    std::vector<std::array<u32, 3>> triangles;   // indices into the input positions; winding as the input's
    std::vector<u64>                keys;        // per output triangle, the key of the triangles it replaces
};

// `keys` holds one key per input triangle; empty means they all share one. Triangles with different keys are
// never merged. A region whose outline cannot be triangulated exactly keeps its input triangles.
MergedTriangles merge_coplanar(std::span<const Vec3> positions, std::span<const std::array<u32, 3>> triangles,
                               std::span<const u64> keys = {}, const CoplanarMergeOptions& options = {});

}  // namespace echo::codecs

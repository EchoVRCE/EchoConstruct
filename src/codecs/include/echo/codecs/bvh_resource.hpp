#pragma once

// CBVHResourceWin10 -- the level's static-raycast collision: an Intel Embree 1.0 BVH2<Triangle4>.
//
// On disk: an 80-byte header (two CMemBlock descriptors carrying |A| at +8 and |B| at +40, flags = 1
// at +28 and +60, everything else zero on 32/32 levels), then block A, then block B.
//   A: triangles, 4-wide SoA, 224 B per group of four. Rows 0-2 v0, 3-5 e1 = v0 - v1, 6-8 e2 = v2 - v0,
//      9-11 Ng = e1 x e2, 12 geomID, 13 primID. Unused lanes are zero with geomID = primID = ~0.
//   B: 64-byte BVH2 nodes. Per axis the four floats are (lo child0, lo child1, hi child0, hi child1),
//      then child0 and child1 refs at +48/+52 and two never-used slots at +56/+60 (0x80000000 on every
//      reachable node, 0 on allocator slack). A ref with bit 31 set is a leaf covering `payload & 31`
//      quads from quad `payload >> 5`; otherwise the node index is ref / 8. Node 0 is the root.
// Layout, sign convention and the Embree identification: our notes
// Stock blocks carry allocator slack (|A| is a multiple of 16,384 triangles), so a rebuilt file is
// judged by ray queries, not bytes.

#include <cstdint>
#include <span>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::codecs {

inline constexpr std::size_t kBvhHeaderBytes = 80;
inline constexpr std::size_t kBvhQuadBytes = 224;
inline constexpr std::size_t kBvhNodeBytes = 64;
inline constexpr u32 kBvhLeafBit = 0x80000000u;
inline constexpr u32 kBvhEmptyRef = 0x80000000u;   // a leaf of zero quads: Embree's emptyNode
inline constexpr u32 kBvhPaddingId = 0xFFFFFFFFu;

// One slot of block A, as stored.
struct BvhTriangle {
    Vec3 v0, e1, e2, ng;
    u32 geom_id{kBvhPaddingId};
    u32 prim_id{kBvhPaddingId};

    bool is_padding() const noexcept;
    Vec3 v1() const noexcept { return {v0.x - e1.x, v0.y - e1.y, v0.z - e1.z}; }
    Vec3 v2() const noexcept { return {v0.x + e2.x, v0.y + e2.y, v0.z + e2.z}; }
};

struct BvhNode {
    Vec3 lo[2], hi[2];
    u32 child[2]{kBvhEmptyRef, kBvhEmptyRef};
    u32 unused[2]{kBvhEmptyRef, kBvhEmptyRef};
};

struct BvhResource {
    std::vector<BvhTriangle> triangles;   // block A, a multiple of 4 slots
    std::vector<BvhNode> nodes;           // block B
};

Result<BvhResource> decode_bvh_resource(std::span<const u8>);
Result<std::vector<u8>> encode_bvh_resource(const BvhResource&);

// A world-space collision triangle and its Embree identity. geom_id/prim_id are also the key into
// CMaterialTypesBVH, so they must survive a rebuild unchanged.
struct CollisionTriangle {
    Vec3 v0, v1, v2;
    u32 geom_id{};
    u32 prim_id{};
};

// The stored form: e1 = v0 - v1, e2 = v2 - v0, Ng = e1 x e2.
BvhTriangle to_bvh_triangle(const CollisionTriangle&) noexcept;

// The non-padding slots, in slot order. live_triangles keeps the stored form, so unedited geometry
// survives a rebuild bit for bit; collision_triangles gives vertices, where v0 - (v0 - v1) can land
// an ulp from the original v1 and move a ray that grazes an edge onto the neighbouring triangle.
std::vector<BvhTriangle> live_triangles(const BvhResource&);
std::vector<CollisionTriangle> collision_triangles(const BvhResource&);

// Stock's builder policy (Embree 1.0 object-binning SAH over Triangle4 blocks, SAH leaf termination,
// at most 31 triangles per leaf) in the stock node and leaf encoding; padding slots are skipped. No triangles
// gives the 80-byte empty form stock ships for levels without collision.
Result<BvhResource> build_bvh(std::span<const BvhTriangle> triangles);
// How many threads build_bvh scans a big range on; 0, the default, takes the hardware's, up to 8. The tree is the
// same for any count (bvh_byte_identity_tests).
void set_bvh_slices(std::size_t slices) noexcept;
Result<BvhResource> build_bvh(std::span<const CollisionTriangle> triangles);
// The depth of build_bvh(triangles)'s tree (the root is 1, no triangles is 0), counted on build_bvh's own splits
// without writing a node or a triangle. It succeeds exactly when build_bvh does, with the same diagnostics.
Result<std::size_t> bvh_depth(std::span<const BvhTriangle> triangles);

struct BvhHit {
    bool hit{};
    f32 t{};
    u32 geom_id{kBvhPaddingId};
    u32 prim_id{kBvhPaddingId};
};

// Nearest double-sided hit with 0 < t <= t_max. `dir` need not be normalised; t is in its units.
BvhHit trace_bvh(const BvhResource&, Vec3 origin, Vec3 dir, f32 t_max);

}  // namespace echo::codecs

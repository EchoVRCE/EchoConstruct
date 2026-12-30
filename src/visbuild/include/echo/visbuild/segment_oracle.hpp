#pragma once
// The witness oracle (VISZONES 6.3, promoted from the P0 certifier) and the region gate (VZ0 R-REG).
//
// A clear segment between two boxes is a witness that one can see the other. Under `superset` every triangle blocks
// from both sides, more blockers than the game has, so a clear superset segment is a true witness. The game rule
// blocks only on occluding triangles, and a one-sided one only from its front.
//
// The region gate: a dynamic actor (UseVisibility) is drawn only while its bound sphere meets a region visible from
// the camera's cell (CComputeActorVis -> CGLevelCache::QueryVisRegions, first hit). With no such region, or no
// regions at all, it is hidden even when every volume bit is 1, so a PVS without the catch-all region hides
// everything dynamic in added space.
#include <array>
#include <optional>
#include <span>
#include <vector>
#include <echo/codecs/visibility_resource.hpp>
#include <echo_contracts.hpp>

namespace echo::visbuild {

struct OraclePoint {
    double x{}, y{}, z{};
};

// One world triangle; its front face is the side cross(b - a, c - a) points to.
struct OracleTriangle {
    OraclePoint a, b, c;
    bool two_sided{};
    bool occludes{};   // may hide things under the game rule (static, always drawn, opaque)
};

class SegmentOracle {
public:
    static Result<SegmentOracle> build(std::span<const Vec3> triangles);   // superset: every LOD, double-sided, world
    static Result<SegmentOracle> build(std::vector<OracleTriangle> triangles);

    bool clear(OraclePoint from, OraclePoint to, bool superset = true) const;
    // The first of `samples` seeded random point pairs (one in each box) whose superset segment is clear.
    std::optional<std::array<Vec3, 2>> clear_segment(const Obb& from, const Obb& to, u32 samples, u64 seed) const;

private:
    struct Node {
        OraclePoint lo, hi;
        u32 first{}, count{};
    };
    std::vector<OracleTriangle> triangles_;
    std::vector<u32> order_;
    std::vector<Node> nodes_;
};

struct Sphere {
    Vec3 centre{};
    f32 radius{};
};

// The first region (category-3 index) visible from `eye` whose box meets the sphere. A PVS with no volumes sets
// every flag, so every region is visible; an eye inside no cell sees none.
std::optional<u32> first_visible_region(const codecs::VisibilityResource&, Vec3 eye, const Sphere&);
// A UseVisibility actor seen from `eye`: its category-4 bit when it has an index (a spawned actor has none), and the
// region gate.
bool dynamic_drawn(const codecs::VisibilityResource&, Vec3 eye, std::optional<u32> actor_index, const Sphere&);
// The region gate's box test: the sphere meets the region box.
bool region_meets(const codecs::VisibilityBox& region, const Sphere&);

}  // namespace echo::visbuild

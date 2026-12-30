#pragma once
// Cutting a deleted face out of the level's smoothing collision (design decision COLLCUT). Stock collision is
// often a flat layer laid over a prop's surface, such as the slab across an arena window, that matches no render
// mesh. Deleting the face leaves that layer standing; a cut removes the part of it in the face's prism.
#include <array>
#include <memory>
#include <optional>
#include <span>
#include <vector>
#include <echo_contracts.hpp>

namespace echo::codecs {

// A deleted face in world space, swept along its unit normal from -behind to +ahead.
struct CollisionCut {
    std::array<Vec3, 3> face;
    f32                 behind{};
    f32                 ahead{};
};

inline constexpr f32 kCutParallelCos = 0.96592583f;   // cos 15 degrees: a collision triangle this parallel can be cut
inline constexpr f32 kCutDepthMargin = 0.02f;
inline constexpr f32 kCutReach = 0.5f;                // how close a prop vertex is to count as around the face

// The cut for `face`. With `depth_override` > 0 both sides reach that far; otherwise each side reaches the prop's own
// render extent along the normal, over its vertices within kCutReach of the face, plus kCutDepthMargin. That covers a
// layer laid flush with the prop's protruding frame and nothing standing further off.
CollisionCut face_cut(const std::array<Vec3, 3>& face, std::span<const Vec3> prop_vertices, f32 depth_override);

// The cuts with their prisms worked out once and bucketed in space: an export tests every collision triangle against
// what may be thousands of cuts (one per triangle of each deleted slab), so each test meets only the cuts near it.
class CutIndex {
public:
    explicit CutIndex(std::span<const CollisionCut> cuts);
    ~CutIndex();
    CutIndex(const CutIndex&) = delete;
    CutIndex& operator=(const CutIndex&) = delete;
    bool empty() const;

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Render triangles bucketed in space, for owned_by_a_prop over every collision triangle an export cuts.
class RenderIndex {
public:
    explicit RenderIndex(std::span<const std::array<Vec3, 3>> render);
    ~RenderIndex();
    RenderIndex(const RenderIndex&) = delete;
    RenderIndex& operator=(const RenderIndex&) = delete;
    // owned_by_a_prop(tri, render)
    bool owns(const std::array<Vec3, 3>& tri) const;

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// `tri` minus every cut prism it lies in, as triangles keeping its winding; nullopt when no cut takes any of it. Only
// a triangle within 15 degrees of parallel to a cut's face is cut, so floors and side walls stay whole. The caller
// decides which triangles may be cut at all: never collision another prop owns.
std::optional<std::vector<std::array<Vec3, 3>>> cut_triangle(const std::array<Vec3, 3>& tri,
                                                             std::span<const CollisionCut> cuts);
std::optional<std::vector<std::array<Vec3, 3>>> cut_unowned(const std::array<Vec3, 3>& tri, const RenderIndex& owners,
                                                            const CutIndex& cuts);
std::optional<std::vector<std::array<Vec3, 3>>> cut_triangle(const std::array<Vec3, 3>& tri, const CutIndex& cuts);

inline constexpr f32 kOwnTolerance = 0.02f;            // metres: how far a covered collision triangle may stand off

// Whether `tri` comes within kOwnTolerance of any cut's prism: the render triangles worth testing ownership against.
bool reaches_cuts(const std::array<Vec3, 3>& tri, std::span<const CollisionCut> cuts);
bool reaches_cuts(const std::array<Vec3, 3>& tri, const CutIndex& cuts);

// design decision: a prop owns a collision triangle when one of its render triangles is coplanar with it (within 15
// degrees) and covers it, every corner lying within kOwnTolerance of that render triangle. A slab laid across a
// whole window is covered by no single panel, so no prop owns it.
bool owned_by_a_prop(const std::array<Vec3, 3>& tri, std::span<const std::array<Vec3, 3>> prop_render);

// The share of `tri` lying within `gap` of `surface`: of its corners, edge midpoints and inner points, those within
// `gap` of a triangle of `surface` within 15 degrees of parallel. Unlike owned_by_a_prop, many small surface
// triangles may cover one large collision triangle together.
f32 surface_cover(const std::array<Vec3, 3>& tri, std::span<const std::array<Vec3, 3>> surface, f32 gap);

// cut_triangle for a collision triangle no prop owns, by owned_by_a_prop over the live props' render triangles. What
// the export applies to every collision triangle it keeps in place.
std::optional<std::vector<std::array<Vec3, 3>>> cut_unowned(const std::array<Vec3, 3>& tri,
                                                            std::span<const std::array<Vec3, 3>> prop_render,
                                                            std::span<const CollisionCut> cuts);

// Must-fail levers for collision_split_tests. Production never sets them.
enum class CollisionCutFault : u8 { None, IgnoreOwner, OwnByPlane, WholeTriangle, AnyAngle, NoCut };
void set_collision_cut_fault(CollisionCutFault) noexcept;

}  // namespace echo::codecs

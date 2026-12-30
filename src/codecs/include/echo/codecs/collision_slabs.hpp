#pragma once
// Smoothing collision (F3): the stock solver collision no prop owns, such as the slab laid 8 mm off each arena
// window, grouped into slabs a mapper can see, move, resize and delete; plus boxes and panels a mapper places that
// block but never draw. The Document keeps each edited slab and each placed shape as a SmoothingCollision on the
// collision model (BvhModel::smoothing); the export cuts an edited slab out where it shipped and adds its current
// triangles, or a shape's, as collision-only geometry under the record's filter.

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include <echo/codecs/collision_cut.hpp>
#include <echo/codecs/physics_resource.hpp>
#include <echo_contracts.hpp>

namespace echo::model { struct Document; }

namespace echo::codecs {

using Triangle = std::array<Vec3, 3>;

// A solver triangle of a body whose vertices are world positions.
struct SolverTriangle {
    Triangle   corners;
    u32        body{};
    u32        index{};
    u64        surface{~0ull};
    BodyFilter filter;
};

std::vector<SolverTriangle> solver_triangles(const PhysicsResource&);

// One planar connected region of unowned solver triangles sharing one body filter.
struct CollisionSlab {
    u64                   key{};       // body index and the region's shape hash: stable across loads
    std::vector<Triangle> triangles;   // world space, as shipped
    Obb                   box;         // the region's extent in its plane; half.z is a nominal thickness
    BodyFilter            filter;
    u64                   surface{~0ull};
    f32                   area{};
    u64                   shared_key{};   // nonzero: the key slab_key gave this slab and another too, which records saved before keys were unique carry
};

inline constexpr f32 kSlabPlaneCos = 0.99939083f;   // cos 2 degrees
inline constexpr f32 kSlabPlaneGap = 0.01f;         // metres off a neighbour's plane that still counts as coplanar
inline constexpr f32 kSlabThickness = 0.01f;        // half.z of a slab's box, so its handles have a face to grab

// The slabs among `solver`: triangles no prop owns by owned_by_a_prop over `prop_render`, joined where they share a
// corner, lie in one plane and carry one filter. Ascending key.
std::vector<CollisionSlab> find_slabs(std::span<const SolverTriangle> solver, std::span<const Triangle> prop_render);

// The slabs of the level `doc` holds: its stock solver triangles against its props' stock CBVH soups. Empty when
// the Document has no readable collision model.
std::vector<CollisionSlab> level_slabs(const model::Document& doc);
// Per slab, the share of its area lying within `gap` of `render` (surface_cover over its triangles, area-weighted).
std::vector<f32> render_cover(std::span<const CollisionSlab> slabs, std::span<const Triangle> render, f32 gap);
// `cover` (render_cover of `slabs` over a surface) once `changed` triangles left that surface or joined it, giving
// `render`: equal to render_cover(slabs, render, gap), measuring again only the slabs within `gap` of a changed one.
std::vector<f32> update_render_cover(std::span<const CollisionSlab> slabs, std::span<const Triangle> render,
                                     std::span<const Triangle> changed, f32 gap, std::vector<f32> cover);

// Whether a triangle coincides with one of a set: each corner within `tolerance` of a distinct corner of a member, in
// any order. A lookup is a hash probe of at most eight cells. The collision a deleted backdrop piece takes with it
// (BACKDEL4): stock CBVH carries the backdrop's render triangles corner for corner, to the bit or within 1 mm.
class CoincidentTriangles {
public:
    CoincidentTriangles(std::span<const Triangle> set, f32 tolerance);
    ~CoincidentTriangles();
    CoincidentTriangles(const CoincidentTriangles&) = delete;
    CoincidentTriangles& operator=(const CoincidentTriangles&) = delete;

    bool contains(const Triangle& tri) const;

private:
    struct Index;
    std::unique_ptr<Index> index_;
};

// The indices of the `collision` triangles `surface` covers whole: surface_cover 1 within `gap`, testing only the
// surface triangles near each.
std::vector<std::size_t> covered_triangles(std::span<const Triangle> collision, std::span<const Triangle> surface, f32 gap);

enum class SmoothingKind : u8 { Slab, Box, Panel };

inline constexpr f32 kPanelHalfThickness = 0.01f;

struct SmoothingCollision {
    u64                   key{};
    SmoothingKind         kind{SmoothingKind::Box};
    bool                  deleted{};          // a slab removed from the level
    Obb                   box;                // where it is now
    Obb                   stock_box;          // Slab: where it shipped
    std::vector<Triangle> stock;              // Slab: its triangles as shipped
    BodyFilter            filter;
    u64                   surface{~0ull};
    friend bool operator==(const SmoothingCollision&, const SmoothingCollision&);
};

SmoothingCollision slab_edit(const CollisionSlab&);
SmoothingCollision smoothing_shape(SmoothingKind, const Obb& box, const BodyFilter& filter, u64 key);
// The record's triangles where it stands now; none for a deleted slab.
std::vector<Triangle> smoothing_triangles(const SmoothingCollision&);
// What takes an edited slab out where it shipped; none for a shape or an untouched slab.
std::vector<CollisionCut> smoothing_cuts(const SmoothingCollision&);
// A slab record that neither moved, resized nor was deleted: the export leaves its stock triangles alone.
bool untouched(const SmoothingCollision&);
// Each slab record saved under a key two slabs shared takes the key of the slab its stock triangles are, so it stays
// on the piece it was made from. `slabs` ascending key, as find_slabs returns them.
void adopt_unique_slab_keys(std::vector<SmoothingCollision>& records, std::span<const CollisionSlab> slabs);

Vec3 apply_rotation(const Quat&, const Vec3&);

// Must-fail levers for collision_slab_tests. Production never sets them.
// FrozenPartialCover: update_render_cover keeps the old shares when it measures only near the change.
enum class SmoothingFault : u8 { None, NoMerge, DropCuts, DropShapes, KeepSharedKeys, FrozenPartialCover };
void set_smoothing_fault(SmoothingFault) noexcept;
SmoothingFault smoothing_fault() noexcept;

}  // namespace echo::codecs

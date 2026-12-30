#pragma once
// Coverage (VISZONES 5.7): the all-open boxes that make every point in reach fall inside some volume of a
// built PVS. The zones are the PVS's culling volumes; a point inside none of them would see nothing (the
// engine's Query finds no cell), so the space between and around them is filled:
//   - an octree over the cube enclosing the reachable box emits the nodes no zone meets, drops the nodes the
//     zone union covers exactly, and emits the mixed nodes at `fill_min`; emitted boxes are merged greedily;
//   - six slabs reach from the cube out to `far`.
// Too many fill boxes doubles `fill_min` up to `max_coarsen` times, then refuses with VIS.BUDGET.
#include <array>
#include <span>
#include <vector>
#include <echo/codecs/visibility_resource.hpp>
#include <echo_contracts.hpp>

namespace echo::visbuild {

struct CoverageSettings { f32 margin{6.f}; f32 fill_min{1.f}; u32 max_fill{512}; u32 max_coarsen{3};
                          f32 slab_overlap{1.f}; f32 far{1.0e5f}; };

struct Coverage {
    std::vector<codecs::VisibilityBox>   fill;
    std::array<codecs::VisibilityBox, 6> slabs{};
    codecs::VisibilityBox                cube{};
    f32 fill_min_used{};
    double zone_volume_overlapped{};   // m^3 of the zone union that fill boxes also cover (culling lost to fill)
    double zone_union_volume{};        // m^3 of the zone union, so the overlap can be reported as a share
};

// Each fill box is grown by this much on every side, so float rounding of adjacent boxes' centres and half
// extents never opens a seam between them or against a zone they abut.
inline constexpr f32 kFillPad = 1.0e-3f;

Result<Coverage> build_coverage(std::span<const codecs::VisibilityBox> zones, Aabb reachable, const CoverageSettings&);

// True when the zones' union contains `box`: an exact convex difference in double that leaves no piece thicker
// than 1e-6 m across any of its faces.
bool box_inside_union(const Aabb& box, std::span<const codecs::VisibilityBox> zones);

// Must-fail levers (VISZONES 7.3).
struct CoverageFaults {
    bool inside_by_corners{};   // box_inside_union accepts a box whose corners each lie in some zone
    bool no_fill{};             // build_coverage emits no fill boxes, only the slabs
};
void set_coverage_faults(const CoverageFaults&);

}  // namespace echo::visbuild

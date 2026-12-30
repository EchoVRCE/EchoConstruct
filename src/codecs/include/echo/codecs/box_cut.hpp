#pragma once
// Box Cut (BOXCUT): a triangle mesh minus everything inside an oriented box. Each triangle the box touches is
// clipped against the box's six faces (Sutherland-Hodgman, one triangle at a time); its parts outside the box are
// kept and the part inside is dropped. Where the surface crosses a box face in a closed loop, the loop is
// triangulated on that face to close the cut end (a cap). A crossing that does not close (the surface is open, or
// it runs off the face's edge) is left open and counted.

#include <array>
#include <span>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::codecs {

// A vertex the cut made: a blend of corners of one source triangle, weights summing to 1. Unused slots carry
// weight 0. A cap vertex lies on box face `cap_face` and takes that face's inward normal.
struct CutVertex {
    std::array<u32, 3> corner{};
    std::array<f32, 3> weight{};
    Vec3               position{};   // the blend of the corners' positions
    i32                cap_face{-1};  // -1: not a cap vertex; else 2 * axis + (0 for the -axis face, 1 for +axis)
};

struct CutTriangle {
    u32                source{};   // the source triangle it came from; for a cap, a triangle its loop crosses
    std::array<u32, 3> vertex{};   // into BoxCutResult::vertices
};

struct BoxCutResult {
    std::vector<u8>          replaced;   // per source triangle: 1 when the cut took any of it (its kept parts are in `pieces`)
    std::vector<CutVertex>   vertices;
    std::vector<CutTriangle> pieces;     // the kept parts of the replaced triangles, wound as their sources
    std::vector<CutTriangle> caps;       // wound to match the surface around them
    u32                      replaced_count{};
    u32                      closed_loops{};
    u32                      open_chains{};
};

// Box face `face`'s outward unit normal in model space (see CutVertex::cap_face).
Vec3 box_face_normal(const Obb& box, i32 face);

// `positions` and `indices` (three per triangle) are in the box's space. Only triangles whose bounds meet the box
// are clipped; every other triangle is untouched (replaced == 0).
BoxCutResult box_cut(std::span<const Vec3> positions, std::span<const u32> indices, const Obb& box, bool caps);

// A plane slice (SLICE) is a Box Cut: the box returned covers every one of `points` on the removed side of the
// plane through `plane.pos` with normal `plane.rot`'s +z (behind it when `keep_front`, in front otherwise), with a
// margin, so its face on the plane is the only one that crosses the surface. `plane.half` is not used. With
// nothing on the removed side the box only rests on the plane and cuts nothing.
Obb slice_box(const Obb& plane, bool keep_front, std::span<const Vec3> points);

// Must-fail lever for box_cut_tests (--mutant slice-flipped): slice_box removes the side it should keep.
void set_slice_box_flipped(bool) noexcept;

}  // namespace echo::codecs

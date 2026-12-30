#pragma once

// Collision of a split stock prop (MATERIALS_SPLITTER §6.6, audit R2-6). The prop's stock soup is divided
// between the faces a split takes and the faces it leaves: stock triangles wholly over one side stay as
// they are, and a triangle crossing the cut is rebuilt for each side from that side's own faces.

#include <span>

#include <echo/codecs/collision_model.hpp>

namespace echo::codecs {

struct SoupSplit {
    CarriedCollision rest;     // under the faces the split leaves
    CarriedCollision taken;    // under the taken faces
    u32 straddling{};          // soup triangles that crossed the cut
    u32 clipped{};             // sides of those rebuilt by clipping the stock triangle, not from render faces
};

// Exact is the shipping rule. The other two are must-fail levers for collision_split_tests.
//   VoteOnly     a crossing triangle goes whole to the side most of its samples lie over
//   ReplaceOnly  a crossing triangle is always replaced by render faces, however little of it they cover
enum class SoupSplitMethod : u8 { Exact, VoteOnly, ReplaceOnly };

// `soup`, `render_pos` and `render_idx` are in the same model space: the soup from collision_of_prop, the
// render triangles the near tier of the model the soup belongs to. `render_taken` holds one flag per
// render triangle; a missing flag reads as not taken, and a triangle naming a vertex it lacks is ignored.
// Both sides keep the soup's asset and surface; the caller names the derived assets.
//
// Each soup triangle is sampled on a barycentric grid (`sample_step` apart, 4 to 64 samples). A sample
// takes the side of its nearest render triangle within `reach`; failing that, of the first render triangle
// along the soup triangle's normal within kProxyOffset (stock collision is often a plane in front of
// recessed render geometry); failing both, the rest. A crossing triangle is replaced, per side, by that
// side's render triangles whose centroids project inside it within `reach`, when those cover at least
// 95 % of the side's share of it; otherwise by the stock triangle clipped, in its own plane, to that
// share, the share being the triangle inside or outside the taken faces' projection.
inline constexpr f32 kProxyOffset = 1.0f;
SoupSplit split_soup(const CarriedCollision& soup, std::span<const Vec3> render_pos, std::span<const u32> render_idx,
                     std::span<const u8> render_taken, f32 sample_step = 0.1f, f32 reach = 0.25f,
                     SoupSplitMethod method = SoupSplitMethod::Exact);

// "Match visible faces": a part's soup is every render triangle on its side, unchanged.
CarriedCollision match_visible_faces(const CarriedCollision& soup, std::span<const Vec3> render_pos,
                                     std::span<const u32> render_idx, std::span<const u8> render_taken, bool taken_side);

// A face edit's collision: each side is exactly its own render triangles (match_visible_faces), so stock collision
// that sat any distance off a deleted face cannot outlive it. The prop's whole stock soup is released by the
// caller; only its asset and surface carry over.
SoupSplit rebuild_soup(const CarriedCollision& soup, std::span<const Vec3> render_pos, std::span<const u32> render_idx,
                       std::span<const u8> render_taken);

}  // namespace echo::codecs

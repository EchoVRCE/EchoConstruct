#pragma once
// Coarser collision for an imported model: close enough, not every face. Both shapes are plain
// triangle soups, so the export builds, caps and splits them exactly as it does a model's own triangles.
#include <array>
#include <optional>
#include <span>
#include <string_view>
#include <vector>
#include <echo_contracts.hpp>

namespace echo::codecs {

// How an imported model's collision is built from its triangles (registry::kFieldCollisionShape).
// A component without the field is Exact, which is what every project saved before the field had.
// Box, Sphere and Capsule are closed primitives fitted around every vertex of the model.
enum class CollisionShape : u32 { Exact = 0, ConvexHull = 1, Simplified = 2, Box = 3, Sphere = 4, Capsule = 5 };

inline constexpr u32 kHullMaxVertices = 256;      // at most 508 triangles
inline constexpr u32 kSimplifyCellsPerAxis = 32;  // grid cells along the model's longest side
inline constexpr f32 kSimplifyMinCell = 0.05f;    // metres: small props keep 5 cm detail
inline constexpr f32 kSimplifyMaxCell = 0.5f;     // metres: big models stay within half a metre

struct CollisionMesh {
    std::vector<Vec3>               positions;   // only the vertices the triangles use
    std::vector<std::array<u32, 3>> triangles;
};

// The convex hull of `points` (quickhull). Faces wind like `reference`, the model's own triangles over the same
// points: outward when they enclose positive volume, else the other way. Stops adding vertices at `max_vertices`,
// which leaves the hull a little inside the farthest-out remaining points. Empty when the points are flat, collinear
// or fewer than four, or when rounding breaks the hull; the caller keeps the exact triangles then.
CollisionMesh convex_hull(std::span<const Vec3> points, std::span<const std::array<u32, 3>> reference,
                          u32 max_vertices = kHullMaxVertices);

// The triangles with their vertices snapped together on a grid (vertex clustering): each cell's vertices become
// their mean, and triangles that collapse lose their area and are dropped. Winding is kept. Empty when nothing
// keeps any area.
CollisionMesh simplify_by_clustering(std::span<const Vec3> positions, std::span<const std::array<u32, 3>> triangles);
// The axis-aligned box around `points`, 12 triangles. Empty when the box is flat on any axis.
CollisionMesh collision_box(std::span<const Vec3> points);
// The sphere about the box centre of `points` that holds every one of them. Empty when they are all one point.
CollisionMesh collision_sphere(std::span<const Vec3> points);
// The capsule along the longest side of the box of `points`, as thin as holds every one of them, caps included.
// Empty when the points lie on one line.
CollisionMesh collision_capsule(std::span<const Vec3> points);
// `shape`'s collision for a model's triangles, wound like `triangles` as convex_hull is. Empty for Exact, and wherever
// the shape's own function is empty: the caller keeps the exact triangles then.
CollisionMesh shaped_collision(CollisionShape shape, std::span<const Vec3> positions,
                               std::span<const std::array<u32, 3>> triangles);
// Every edge is shared by exactly two triangles: the mesh has no hole or open rim.
bool collision_mesh_closed(const CollisionMesh&);

// The agent's words for the shapes: exact, convex, simplified, box, sphere, capsule. nullopt for any other word.
std::optional<CollisionShape> collision_shape_from_word(std::string_view);
namespace detail {
// Test hook (models-capsule-open): the capsule is built without its caps.
void set_open_capsule_mutant(bool on) noexcept;
}

}  // namespace echo::codecs

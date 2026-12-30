#pragma once

// Face picking for the splitter's face mode: one model's drawn triangles in its own space, an SAH
// BVH over them for hover picks, and position-welded adjacency for growing a click into a face.
// Built once per model (LiveScene::model_faces caches it) and read-only afterwards, except for the
// flood's visit stamps: one ModelFaces is used from one thread at a time.

#include <array>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include <echo/renderer/affine.hpp>
#include <echo/renderer/box_bvh.hpp>
#include <echo/renderer/mesh_scene.hpp>

namespace echo::render {

// The model's triangles are numbered flat, draw after draw in batch order: a "model triangle".
struct FaceDraw {
    u32 first_triangle{};
    u32 triangle_count{};
    u32 mesh_row{MeshBatch::kNoMeshRow};
    u32 row_triangle_base{};   // the draw's first triangle within its mesh row
    u64 material{};
};

// A triangle by what the model's resource calls it: its mesh-table row and its index in that row.
struct RowTriangle {
    u32  mesh_row{MeshBatch::kNoMeshRow};
    u32  triangle{};
    auto operator<=>(const RowTriangle&) const = default;
};

struct FaceBuildOptions {
    // Off, adjacency follows shared vertex indices instead of welded positions, so a UV or normal
    // seam splits a flat panel: the m12 must-fail.
    bool weld_positions{true};
};

// Moller-Trumbore, two-sided, in double precision: in float a 10 m sliver a few millimetres wide
// reports hits a centimetre outside itself. Every pick (LiveScene's and the BVH's) uses this one test.
bool ray_triangle(Vec3 origin, Vec3 dir, Vec3 a, Vec3 b, Vec3 c, f32& t) noexcept;

inline constexpr f32 kWeldMetres = 1e-4f;
inline constexpr f32 kFaceDegrees = 1.f;
inline constexpr f32 kGrowDegrees = 30.f;

class ModelFaces {
public:
    static constexpr u32 kNone = 0xFFFFFFFFu;

    // `batches` are one model's draws over `vertices` / `indices` (MeshScene layout).
    static std::shared_ptr<const ModelFaces> build(std::span<const MeshVertexPNT> vertices, std::span<const u32> indices,
                                                   std::span<const MeshBatch> batches, FaceBuildOptions = {});

    u32                       triangle_count() const noexcept { return static_cast<u32>(normals_.size()); }
    std::span<const FaceDraw> draws() const noexcept { return draws_; }
    u32                       draw_of(u32 triangle) const noexcept;
    RowTriangle               row_triangle(u32 triangle) const noexcept;
    std::array<Vec3, 3>       corners(u32 triangle) const noexcept;
    Vec3                      normal(u32 triangle) const noexcept { return normals_[triangle]; }   // unit; zero when degenerate
    double                    build_ms() const noexcept { return build_ms_; }
    std::size_t               bvh_nodes() const noexcept { return bvh_.node_count(); }

    struct Hit {
        u32 triangle{kNone};
        f32 t{};
    };
    // The nearest triangle along the model-space ray; on equal distance the lower model triangle,
    // which is what the exhaustive walk in model order returns.
    std::optional<Hit> intersect(Vec3 origin, Vec3 dir, u32* triangle_tests = nullptr) const;
    std::optional<Hit> intersect_exhaustive(Vec3 origin, Vec3 dir) const;
    // The triangles whose boxes overlap the model-space box [lo, hi], through the pick BVH; `out` is replaced.
    void triangles_in_box(Vec3 lo, Vec3 hi, std::vector<u32>& out) const;

    // Appends to `out` every triangle reachable from `seeds` across welded edges within each seed's
    // draw whose normal is within `max_degrees` of `plane_normal`; a negative angle accepts any normal.
    // Seeds are included. `out` comes back sorted and unique.
    void flood(std::span<const u32> seeds, Vec3 plane_normal, f32 max_degrees, std::vector<u32>& out) const;
    // The face under a click: the seed's draw-connected triangles within 1 degree of its plane.
    std::vector<u32> face_at(u32 seed) const;
    // Every triangle of every draw that uses the seed's material.
    std::vector<u32> same_material(u32 seed) const;
    // How many faces `triangles` (sorted, unique) make: components joined by welded edges within
    // one draw, each within 1 degree of the plane of its lowest triangle.
    u32 count_faces(std::span<const u32> triangles) const;
    // The edges of `triangles` (sorted, unique) that no other triangle of the set shares, as
    // model-space corner pairs appended to `out`.
    void boundary(std::span<const u32> triangles, std::vector<std::array<Vec3, 2>>& out) const;

    // The batch layout this was built from; LiveScene rebuilds when a group's batches no longer match.
    struct Range {
        u32  first_index;
        u32  index_count;
        i32  base_vertex;
        bool operator==(const Range&) const = default;
    };
    bool built_from(std::span<const MeshBatch>) const noexcept;

private:
    void build_bvh();
    void build_adjacency(std::span<const MeshVertexPNT> vertices, std::span<const u32> indices,
                         std::span<const MeshBatch> batches, const FaceBuildOptions&);
    bool same_face(u32 triangle, Vec3 plane_normal, f32 min_cos) const noexcept;
    u32  next_stamp() const;

    std::vector<FaceDraw> draws_;
    std::vector<Range>    ranges_;
    std::vector<Vec3>     corners_;   // 3 per triangle
    std::vector<Vec3>     normals_;
    std::vector<u32>      welded_;    // 3 per triangle: the corner's welded vertex
    std::vector<u32>      neighbour_first_;
    std::vector<u32>      neighbours_;   // same-draw triangles sharing a welded edge
    BoxBvh                bvh_;
    double                build_ms_{};

    mutable std::vector<u32> stamp_;
    mutable u32              stamp_now_{};
};

// What the viewport draws for face mode: `selected` filled, `hovered` outlined, both model
// triangles of the placement's model. An empty overlay (placement kNone) draws nothing.
struct FaceOverlay {
    u32              placement{ModelFaces::kNone};
    std::vector<u32> selected;
    std::vector<u32> hovered;
    bool operator==(const FaceOverlay&) const = default;
};

// The overlay's world-space geometry: filled triangles and outline segments, as the overlay
// pipeline's {pos, rgba} vertices.
struct FaceOverlayVertex {
    f32 pos[3];
    u32 rgba;
};
inline constexpr u32 kFaceFillRgba = 0x8000A0FFu;      // 0xAABBGGRR: translucent orange
inline constexpr u32 kFaceOutlineRgba = 0xFF40FFFFu;   // bright yellow
void build_face_overlay(const ModelFaces&, const Affine& world, const FaceOverlay&,
                        std::vector<FaceOverlayVertex>& fill, std::vector<FaceOverlayVertex>& lines);

}  // namespace echo::render

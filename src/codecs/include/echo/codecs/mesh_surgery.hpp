#pragma once

// Mesh surgery on stock models: a ModelEditBody (a keep-set per near row, a material remap and a
// COLOR0 remap) applied to the root model's bytes. Every recipe, keep-all included, runs the same
// copy path, so an unedited recipe reproduces the root byte for byte only if that path is right.

#include <compare>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/mesh_resource.hpp>
#include <echo_contracts.hpp>

namespace echo::codecs {

// Test lever, like ChartPlanOptions: shifts every vertex record copy by this many source records.
// Production never sets it.
struct DeriveOptions {
    std::int32_t inject_copy_offset = 0;
    // Test lever: regenerates coarse tiers without LockBorder, so the border test can go red.
    bool         inject_unlocked_border = false;
    // Test lever: skips the measured 0.02 m bound on regenerated rows, so the deviation test can go red.
    bool         inject_unguarded_lod = false;
    // Test lever: leaves this many bytes between a cut vertex buffer's streams, so the game-view test can go red.
    std::uint32_t inject_stream_gap = 0;
};

struct DeriveStats {
    std::uint32_t rows_copied{};
    // Box cuts (ModelEditBody::cuts) over the near rows: triangles replaced, cap triangles made, and crossings left
    // open because the surface there is not closed.
    std::uint32_t cut_replaced{}, cut_caps{}, cut_open_chains{};
};

// Where an output vertex came from: a root mesh row and a vertex of that row's buffer.
struct VertexSource {
    std::uint32_t row{};
    std::uint32_t vertex{};
    bool operator==(const VertexSource&) const = default;
};

struct DerivedModel {
    MeshBlobPair                           bytes;
    std::vector<std::vector<VertexSource>> vertex_source;   // [output mesh row][output vertex]
    DeriveStats                            stats;
    // Every row, every draw and every row's vertex count survive, so the root's +800 table,
    // descriptor words and +864 lightmap still describe the output and are copied.
    bool                                   row_preserving{};
};

// `kept` holds one entry per row of the near tier (rows_for_distance(0)), each a list of
// row-relative triangle ranges; an empty outer list keeps every triangle. A row that keeps no
// triangle is dropped, and so is a draw that keeps none. A vertex is dropped only when every
// triangle that used it was removed; the survivors keep their order. Cutting a model that has
// populated coarse tiers regenerates them from the cut near rows (meshopt_simplify, border locked,
// absolute error 0.02 m, every near vertex measured within 0.02 m of its regenerated draw); a row
// that simplifies to more than 0.9 of its input keeps full detail and the result carries a
// MODEL.LOD.KEPT_FULL warning. The recipe's box cuts then apply to each near row (codecs::cut_mesh_row), and the
// coarse tiers are regenerated from the cut rows.
// A recipe with lod_bands draws those levels instead of the root's: the near rows, then each level simplified from them
// with the same locked borders, measured within about two headset pixels of the near level at the distance it starts,
// and keeping normals and texture UVs in place. Its rows only use vertices the near rows hold.
Result<DerivedModel> derive_model(const model::ModelEditBody& edit, std::span<const std::uint8_t> root_header,
                                  std::span<const std::uint8_t> root_gpu, std::uint64_t new_key,
                                  DeriveOptions options = {});

// A coarser level of an imported mesh, made the way derive_model makes a stock one. It uses a subset of `near`'s
// vertices, so texture and lightmap UVs stay valid. near_submesh: per submesh of `body`, the near submesh it came from;
// near_vertex: the same per vertex. second_paint: the vertices' second color, when they have one, kept like the first.
struct SimplifiedBody {
    model::MeshBody            body;
    std::vector<std::uint32_t> near_submesh, near_vertex;
};
Result<SimplifiedBody> simplify_mesh_body(const model::MeshBody& near, float ratio, float from_m, std::span<const std::uint32_t> second_paint = {});

// The squared distance from p to the triangle abc, each three floats.
double point_triangle_distance2(const float* p, const float* a, const float* b, const float* c);

// Rewrites a model header so that detail level `level` alone is drawn, at every distance (the editor's level preview).
// False, writing nothing, when the model has no such level.
bool show_one_level(std::span<std::uint8_t> header, std::uint32_t level);

// Keep-sets, shaped like ModelEditBody::kept: one list of row-relative triangle ranges per row of
// the root's near tier, ascending, disjoint and non-empty; an empty outer list keeps everything.
// Recipes flatten to the root, so every keep-set and every TriangleRef is root-relative.
using KeepSet = std::vector<std::vector<model::KeptRange>>;

// A triangle of the root's near tier: its position in that tier (the index into a KeepSet) and its
// index within that row.
struct TriangleRef {
    std::uint32_t row{};
    std::uint32_t triangle{};
    auto operator<=>(const TriangleRef&) const = default;
};

// Triangle count of each near-tier row: the extent every keep-set is relative to.
std::vector<std::uint32_t> near_row_triangles(const MeshResource& root);

KeepSet keep_all();
// `kept` without `taken` (the part a split leaves), and `kept` restricted to `taken` (the piece).
// Duplicates in `taken` are harmless; a ref outside the near tier is refused (MODEL.KEEP.RANGE).
Result<KeepSet> keep_minus(const KeepSet& kept, std::span<const std::uint32_t> row_triangles,
                           std::span<const TriangleRef> taken);
Result<KeepSet> keep_only(const KeepSet& kept, std::span<const std::uint32_t> row_triangles,
                          std::span<const TriangleRef> taken);
// The root triangle behind triangle `derived.triangle` of the derived model's near row
// `derived.row`, where the derived model was made from `kept`. Empty when there is no such triangle.
std::optional<TriangleRef> root_triangle(const KeepSet& kept, std::span<const std::uint32_t> row_triangles,
                                         TriangleRef derived);

// One side of a split index list: `remap[new vertex] = source vertex`, in first-use order, and the
// side's triangles in source order, indexing the new vertices. A vertex both sides use is in both.
struct SplitSide {
    std::vector<std::uint32_t> remap;
    std::vector<std::uint32_t> indices;
};
struct SplitPlan {
    SplitSide rest;    // triangles with taken[t] == 0
    SplitSide piece;   // triangles with taken[t] != 0
};
// `taken` holds one flag per triangle of `indices`.
Result<SplitPlan> plan_split(std::span<const std::uint32_t> indices, std::span<const std::uint8_t> taken);

// An imported mesh split in two. Each body takes every per-vertex array through its remap, keeps
// its triangles' order, rebuilds the submesh ranges and drops submeshes left empty. Both bodies
// carry the source's split_root (the caller names the source when it has none yet) and set
// geometry_cut. A split that would leave either side without a triangle is refused.
struct BodySplit {
    model::MeshBody            rest;
    model::MeshBody            piece;
    std::vector<std::uint32_t> rest_remap;    // rest vertex -> source vertex
    std::vector<std::uint32_t> piece_remap;   // piece vertex -> source vertex
};
Result<BodySplit> split_mesh_body(const model::MeshBody& body, std::span<const std::uint8_t> taken);

}  // namespace echo::codecs

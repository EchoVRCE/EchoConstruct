#pragma once

// The form every shipped LEVEL solver body has, and the builder that produces it.
//
// A level body is a run of hulls. Each hull owns a contiguous range of the body's vertices, edges
// and triangles, and no triangle names a vertex outside its hull. The +168 table holds one 84-byte
// node per hull: the six u16 ranges, then the hull's 18-DOP (nine axis minima, nine maxima) over
// its vertices in f32. CPhBody::StaticMultibody* binary-searches those ranges and
// StaticMultibodyHull_ hands the DOP to the mid-phase, so a body without nodes gets no culling.
// Edge order and topology, triangle edge words and owners are the engine's PrepareEdges over the
// body's own triangle order; the edges' float metrics are carried (see StaticHull). Triangle words 3..5 index +392, a table of unit
// corner directions each hull keeps as one contiguous run, or all three are ~0. A level body has no
// normals, rest vertices, adjacency, independent sets or skinning frames, and its header bounds
// stay empty. All 94 level bodies of the 24 shipped levels that carry any rebuild byte-exact from
// their own hulls.

#include <array>
#include <span>
#include <vector>

#include <echo_contracts.hpp>
#include <echo/bakes/sphgeo_prepare.hpp>

namespace echo::bakes {

// Words 9..12 of every level triangle record.
inline constexpr std::array<u32, 4> kLevelTriangleTail = {kNoIndex, kNoIndex, 0, 0};

// The stock baker never lets a body pass these; the node ranges are u16.
inline constexpr std::size_t kMaxBodyEdges = 32767;
inline constexpr std::size_t kMaxBodyTriangles = 32767;
inline constexpr std::size_t kMaxBodyVertices = 65535;
// The largest hull any of the 94 shipped level bodies holds (10,339 hulls censused).
inline constexpr std::size_t kMaxHullTriangles = 998;
inline constexpr std::size_t kMaxHullVertices = 612;

// The engine scan-converts each solver body into zone cells and refuses the level ("Failed to load level",
// cphbody.cpp: "would scan convert into over a million cells") when one covers more. Every stock zone has
// cell size 3.0 x 0.5 = 1.5 m (2,243 of 2,243 CPhData headers), the size the engine logged.
inline constexpr double kZoneCellSize = 1.5;
inline constexpr double kMaxZoneCells = 500000.0;   // half the engine's limit: its rounding is not known exactly

// Cells a box covers, rounded up on every axis with one spare cell.
double zone_cell_count(const Vec3& lo, const Vec3& hi);

struct StaticHull {
    std::vector<Vec3>               vertices;
    std::vector<std::array<u32, 3>> triangles;        // hull-local vertex indices
    std::vector<std::array<u32, 3>> corners;          // per triangle, hull-local +392 rows or all kNoIndex
    std::vector<Vec3>               corner_directions;
    std::vector<u64>                materials;        // per triangle, the +616 CSymbol64
    // Per hull edge in edge order, (length, dihedral, opp_distance) as the stock baker stored them, or
    // empty to derive them. The baker computed them from coordinates finer than the f32 vertices it
    // wrote, so they do not all re-derive exactly (21% of dihedrals do); an isometry keeps all three.
    std::vector<std::array<f32, 3>> edge_metrics;
};

struct StaticNode {
    std::array<u16, 6> ranges{};   // vertex first, count; edge first, count; triangle first, count
    std::array<f32, 9> min{};
    std::array<f32, 9> max{};
};
static_assert(sizeof(StaticNode) == 84);

struct StaticBody {
    std::vector<Vec3>                 vertices;
    std::vector<std::array<u32, 13>>  triangles;
    std::vector<PreparedEdge>         edges;
    std::vector<StaticNode>           nodes;
    std::vector<u32>                  vertex_owner;
    std::vector<u32>                  edge_owner;
    std::vector<Vec3>                 corner_directions;
    std::vector<u64>                  materials;
};

// Refuses a body or a hull past the stock limits above, a hull whose triangle names a vertex or a corner row
// out of range, a triangle with some corner words set and others not, and a hull whose per-triangle
// or per-edge tables do not match its triangles or edges.
Result<StaticBody> bake_static_body(std::span<const StaticHull> hulls);

// A level triangle soup as stock-sized hulls. Vertices at one position are welded (the engine's edges
// pair by vertex index, and 10,329 of 10,339 stock hulls are welded). A connected piece that
// fits one hull stays whole; larger pieces break into single triangles. The pieces are then grouped by
// recursive spatial splits until each group fits kMaxHullTriangles, kMaxHullVertices and kMaxZoneCells
// (a piece too wide for kMaxZoneCells breaks into single triangles too). The engine
// needs no connectivity, since it tests a hull's triangles and edges one by one inside its DOP. 9% of stock
// hulls hold several pieces. Each triangle lands in exactly one hull, in soup order within it, with
// `material` and no corner rows. Hulls come out in spatial order. The triangles must name `positions`.
std::vector<StaticHull> pack_static_hulls(std::span<const Vec3> positions,
                                          std::span<const std::array<u32, 3>> triangles, u64 material);

// Edge count of a hull alone, for packing hulls into bodies under kMaxBodyEdges.
std::size_t static_hull_edge_count(const StaticHull& hull);

}  // namespace echo::bakes

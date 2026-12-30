#pragma once

// The engine's CPhGeo::Prepare chain for a static triangle body, ported from
// <ECHO_ROOT>\types\sphgeo_prepare.py (itself replicated from the game's own function and checked
// bit-exact against stock bodies). Given a body's vertices and triangles it derives every array
// the solver reads from an SPhGeoFull: cluster order, edges, feature ownership and adjacency,
// independent edge sets, rest vertices, bounds, normals and skinning frames.
//
// It does not build the +168 mid-phase tree or the +392 array. A body without them is the form
// the runtime CPhBody::SetupBox path produces.

#include <array>
#include <span>
#include <vector>

#include <echo_contracts.hpp>
#include <echo/bakes/bake_types.hpp>

namespace echo::bakes {

struct PreparedEdge {
    u32 va{}, vb{};
    u32 opp_a{kNoIndex}, opp_b{kNoIndex};
    u32 tri_a{}, tri_b{kNoIndex};
    u32 face_count{};
    f32 length{};
    f32 dihedral{};        // +inf on a boundary edge
    f32 opp_distance{};
    u32 slot_a{}, slot_b{kNoIndex};
};

struct PreparedGeo {
    std::vector<Vec3>               vertices;
    std::vector<std::array<u32, 3>> triangles;        // in cluster order
    std::vector<u32>                triangle_order;   // triangles[i] is input triangle triangle_order[i]
    std::vector<std::array<u32, 3>> triangle_edges;
    std::vector<u32>                clusters;         // +248 records
    std::vector<PreparedEdge>       edges;
    std::vector<u32>                vertex_owner;     // +216
    std::vector<u32>                edge_owner;       // +232
    std::vector<u32>                adjacency;        // +264
    std::vector<std::array<u32, 2>> adj_vertices, adj_edges, adj_triangles, adj_tets;
    std::vector<u32>                set_edges;        // +344
    std::vector<std::array<u32, 2>> set_spans;        // +360
    std::vector<Vec3>               rest;             // +200
    std::vector<Vec3>               normals;          // +184
    std::vector<std::array<f32, 12>> skin;            // +408
    Vec3                            centroid;
    f32                             radius{};
    std::array<f32, 18>             kdop{};
    f32                             volume{};
    u32                             flags{};          // geo+376
};

// Refuses a body the u16 cluster packing cannot hold (32768 triangles or more) and any triangle
// that names a vertex out of range.
Result<PreparedGeo> prepare_geo(std::span<const Vec3> vertices,
                                std::span<const std::array<u32, 3>> triangles);

// PrepareEdges, PrepareEdgesData and PrepareFeatureOwnership over the triangles in the order given,
// with no cluster reordering. A shipped level body's edges, triangle edge words and owners are
// exactly this over its own triangle order, on all 94 level bodies.
struct EdgeFeatures {
    std::vector<PreparedEdge>       edges;
    std::vector<std::array<u32, 3>> triangle_edges;
    std::vector<u32>                vertex_owner;
    std::vector<u32>                edge_owner;
};
EdgeFeatures derive_edge_features(std::span<const Vec3> vertices, std::span<const std::array<u32, 3>> triangles);

}  // namespace echo::bakes

#pragma once

// Lightmap UVs for imported meshes (BAKE_LIGHTMAP_REFLECTION 4.2.3, packet BK4b).
//
// The engine reads a lightmapped vertex's UV from the level's "Lightmap UV Buffer": one
// R16G16_UNORM pair per vertex, in vertex order, and a mesh whose span there is not exactly its
// vertex count renders black (L1C). A lightmap parameterisation is therefore per VERTEX, and a seam
// in it splits the vertex, which changes the mesh. `MeshBody::uv1_lightmap` holds those pairs,
// chart-local in [0,1]; the bake's chart planner (BK4a) places each island of them in the level's
// atlas and writes the LIGHTUV pool, and the mesh encoder also carries them in TEXCOORD4.

#include <stop_token>
#include <cstddef>
#include <string>

#include <echo_contracts.hpp>

namespace echo::importers::mesh {

enum class LightmapUvOrigin : u8 { None, Source, Generated };

struct LightmapUvStats {
    std::size_t vertices_in{};
    std::size_t vertices_out{};
    std::size_t triangles{};
    std::size_t degenerate_triangles{};   // kept, with UV (0,0) and no chart
    std::size_t charts{};
    u32         atlas_width{};
    u32         atlas_height{};
};

// Unwraps `body` with xatlas and splits vertices along the chart seams: a split vertex copies every
// attribute of its source vertex, and face order, indices' submesh ranges and render UVs are kept.
// Charts do not overlap and are separated by kLightmapUvPadTexels at the unwrap's own resolution;
// each chart's UV area is proportional to its surface area. The same body always yields the same
// bytes. On failure `body` is unchanged.
inline constexpr u32 kLightmapUvPadTexels = 2;
// A stop request ends the unwrap early: the body is left as it was and IMP.MESH.LIGHTMAP_UV_CANCELLED
// is returned.
Result<LightmapUvStats> generate_lightmap_uv(model::MeshBody& body, std::stop_token stop = {});

// Checks the pairs the engine will read: each UV is quantised to UNORM16 first, then every triangle
// with area is rasterised at the texel centres of a `resolution` x `resolution` grid. A texel
// strictly inside two triangles is an overlap; texels on a shared edge belong to neither.
inline constexpr u32 kLightmapUvCheckResolution = 2048;
struct LightmapUvCheck {
    bool        count_matches{};
    std::size_t out_of_range{};
    std::size_t overlapping_texels{};
    bool ok() const noexcept { return count_matches && out_of_range == 0 && overlapping_texels == 0; }
};
// `first_overlap_only` ends at the first overlap: counting them all takes 15 s where 10,000 triangles each fill the square.
LightmapUvCheck check_lightmap_uv(const model::MeshBody&, u32 resolution = kLightmapUvCheckResolution, bool first_overlap_only = false);

// The import step: keeps a source set that passes the check, otherwise generates one. On return
// `body.uv1_lightmap` is either a valid set (Source or Generated) or empty (None, with `note`
// saying why); an empty set means the mesh is placed unlit.
struct LightmapUvResult {
    LightmapUvOrigin origin{LightmapUvOrigin::None};
    LightmapUvStats  stats;
    std::string      note;
    bool             cancelled{};   // a stop request ended the unwrap; origin is None
};
LightmapUvResult ensure_lightmap_uv(model::MeshBody& body, std::stop_token stop = {});

}  // namespace echo::importers::mesh

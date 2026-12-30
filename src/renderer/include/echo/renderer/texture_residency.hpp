#pragma once
// Which mips of each texture the engine keeps resident, from the camera.
//
// The rule is CGTextureCache's:
//   * every streamed texture ships its 8 smallest mips (a 128x128 top on all 8,416 streamed
//     textures in the bucket; the 3,845 others are fully resident and never stream);
//   * per frame, each streaming system (one model's CGTextureStreamingResource, or one environment
//     batch here) takes the visible instances' samples: d = min over them of
//     max(0, |eye - sphere centre| - sphere radius), s = max of their scales (world / local radius);
//   * per texture, CalculateTextureSizeRequirement:
//         mips = ceil(0.5 * log2((784.66589 / max(d, 1e-6))^2 * s^2 * scale)), floored at 0,
//     and while that is below what is resident, the same at max(0, d - 3) also counts
//     (the object task);
//   * the result is clamped to [8, min(total mips, quality cap)]; the cap is 16 at
//     quality.textures = 2, and a texture several systems name keeps the largest.
// A system none of whose instances is seen asks for 8 on every texture it names.
#include <echo/renderer/camera.hpp>
#include <echo/renderer/material_scene.hpp>
#include <echo/renderer/mesh_scene.hpp>

#include <span>
#include <vector>

namespace echo::render {

inline constexpr u32 kEngineShippedMips = kEngineShippedMipCount;
inline constexpr u32 kEngineMipCapHighTextures = 16;
inline constexpr f32 kEngineStreamLookahead = 3.f;

// CalculateTextureSizeRequirement: the mip count a texture of `area_scale` (world area per UV area, the
// instance scale squared already folded in) needs at `distance` metres.
u32 engine_size_requirement(f32 area_scale, f32 distance) noexcept;

// The object task for one texture: the requirement, the 3 m lookahead below `resident`, then the
// clamp to [kEngineShippedMips, min(total_mips, cap)].
u32 engine_required_mips(f32 area_scale, f32 distance, u32 resident, u32 total_mips,
                         u32 cap = kEngineMipCapHighTextures) noexcept;

struct StreamingTexture {
    u32 texture{};   // into MaterialScene::textures
    f32 scale{};     // world area per UV area at instance scale 1 (CGTextureStreamingData's scale)
};

// The model's bounding sphere in its own space; each drawn placement of `batches` is a sample, its
// scale the placement's largest axis scale (the engine's world radius over local radius).
struct StreamingSystem {
    Vec3                          centre{};
    f32                           radius{};
    std::vector<u32>              batches;
    std::vector<StreamingTexture> textures;
};

struct TextureResidencyPlan {
    std::vector<StreamingSystem> systems;
    std::vector<u32> total_mips;   // per MaterialScene texture
    std::vector<u8>  streams;      // the engine streams it: it ships kEngineShippedMips and has more
};

// One system per model (its placements are the instances), one per environment batch. A texture's
// scale is the largest world-per-UV area over the triangles that sample it -- the value stock
// stores (codecs::max_world_per_uv_area), measured on the draw's own UVs.
// The placements are read at evaluation, so a plan outlives moves; rebuild it when the batches or
// the textures change.
TextureResidencyPlan plan_texture_residency(const MeshScene&, const MaterialScene&);

// What the plan reads of a batch's triangles. A library that only grows keeps it per batch, so a new plan reads the
// triangles of the new batches alone; empty it when the MeshScene is replaced.
struct BatchGeometry {
    Aabb bounds{};
    f32  scale{};   // world area per UV area
    bool measured{};
    bool drawable{};   // it has vertices
};
TextureResidencyPlan plan_texture_residency(const MeshScene&, const MaterialScene&, std::vector<BatchGeometry>& kept);

struct ResidencyView {
    Vec3        eye{};
    const Mat4* view_proj{};   // null: every instance counts as seen (a cube capture's six faces)
};

// Per texture, the mip count the engine keeps resident after these views' samples. `resident` is
// what is resident now (the lookahead depends on it); a texture no system names keeps its count.
std::vector<u32> resident_mips_for(const TextureResidencyPlan&, const MeshScene&, std::span<const ResidencyView> views,
                                   std::span<const u32> resident);

// Texel bytes of a texture's `mips` smallest levels.
u64 texel_bytes_for_mips(const TextureUpload&, u32 mips) noexcept;

}  // namespace echo::render

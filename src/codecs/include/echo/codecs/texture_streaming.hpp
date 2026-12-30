#pragma once

// CGTextureStreamingResourceWin10: the per-model list of streamed textures the engine loads
// unconditionally beside every CGInstancedModelResource (CGInstancedModel::Load). The byte order is
// CGTextureStreamingData::AttachToStream:
//   u64 header | CTable<CSymbol64> textures | u32 n, n x 192-byte sector records
//   | u32 n, n x {u32 texture, f32 scale} | CTable<COBB> | CTableXT<SSectorTSData>
// The last two tables are populated only on level-scale resources; a model's carries two zero
// counts, which is what `spatial_tail` holds for it.

#include <echo_contracts.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace echo::codecs {

inline constexpr std::uint64_t kTextureStreamingHeader = ~std::uint64_t{0};
inline constexpr std::size_t kTextureStreamingSectorRecord = 192;

struct TextureStreamingScale {
    std::uint32_t texture{};
    float scale{};
};

struct TextureStreamingResource {
    std::uint64_t header = kTextureStreamingHeader;
    std::vector<std::uint64_t> textures;
    std::vector<std::uint8_t> sector_records;
    std::vector<TextureStreamingScale> scales;
    std::vector<std::uint8_t> spatial_tail = std::vector<std::uint8_t>(8, 0);
};

Result<TextureStreamingResource> decode_texture_streaming(std::span<const std::uint8_t> bytes);
std::vector<std::uint8_t> encode_texture_streaming(const TextureStreamingResource&);

// True when the resource has the shape every stock model's has: the -1 header, no sector
// records, one scale per texture indexed in order, and empty spatial tables.
bool is_model_texture_streaming(const TextureStreamingResource&);

// A model copy's list (MAT P6b ModelEdit): the root model's list decoded and written again. Refuses
// (TEXSTREAM.DECODE, TEXSTREAM.NOT_MODEL) a list without the per-model shape, whose sector records
// and spatial tables nothing here models.
Result<std::vector<std::uint8_t>> author_model_texture_streaming(std::span<const std::uint8_t> root_list);

// The per-texture scale CGTextureCache::CalcObjectMipRequirementsTask
// feeds CalculateTextureSizeRequirement: the mip it keeps resident is
// ceil(log2(784.67 / distance * sqrt(instance_scale^2 * scale))), so sqrt(scale) is world metres
// per unit of UV and `scale` is an area ratio. Stock stores the LARGEST per-triangle
// world area / uv0 area over the triangles that sample the texture (the densest spot decides the
// mip): 25,447/27,981 stock scales equal one draw's value to 0.1% (texture_author_tests TS).
// Triangles with no UV area are skipped; 0 when no triangle has any.
float max_world_per_uv_area(std::span<const float> positions_xyz, std::span<const float> uv_xy,
                            std::span<const std::uint32_t> indices);

// The scale for a textured draw whose UVs cover no area (point or palette UVs, or none at all):
// the draw's world surface area, which is the texture spanning that surface once. Never 0, which
// would pin the texture at its lowest mip; 1 (a square metre per UV unit) when the surface has no
// area either.
float no_uv_area_scale(std::span<const float> positions_xyz, std::span<const std::uint32_t> indices);

// Whether the engine can stream by `scale`: finite and above 0 (stock: 27,981 of 27,981).
bool is_streamable_scale(float scale);

// A model's resource: `textures` in the order its materials first bind them, `scales[i]` the
// scale of `textures[i]`. The sizes must match.
TextureStreamingResource model_texture_streaming(std::span<const std::uint64_t> textures,
                                                 std::span<const float> scales);

}  // namespace echo::codecs

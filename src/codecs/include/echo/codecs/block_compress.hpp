#pragma once
// Block compression for authored textures, in the three formats stock world materials use:
// BC1 for opaque colour, BC3 for colour with alpha, BC5 for two-channel normal maps.
//
// Input is one RGBA8 surface (R first). Output is the format's blocks, row-major, one block per 4x4
// tile; a surface smaller than a tile, or not a multiple of 4, is padded by repeating its edge
// texels, which is the footprint `dxgi_image_bytes` sizes.
#include <cstdint>
#include <span>
#include <vector>

namespace echo::codecs {

std::vector<std::uint8_t> compress_bc1(std::span<const std::uint8_t> rgba, std::uint32_t width,
                                       std::uint32_t height);
std::vector<std::uint8_t> compress_bc3(std::span<const std::uint8_t> rgba, std::uint32_t width,
                                       std::uint32_t height);
// Red and green only: a tangent-space normal map whose blue is rebuilt by the shader.
std::vector<std::uint8_t> compress_bc5(std::span<const std::uint8_t> rgba, std::uint32_t width,
                                       std::uint32_t height);

// The reference decoders the tests measure the encoders against: one block to 16 RGBA8 texels.
void decode_bc1_block(const std::uint8_t* block, std::uint8_t out_rgba[64]);
void decode_bc4_block(const std::uint8_t* block, std::uint8_t out[16]);

inline constexpr std::uint32_t kFormatBc1 = 71;       // BC1_UNORM
inline constexpr std::uint32_t kFormatBc1Srgb = 72;   // BC1_UNORM_SRGB
inline constexpr std::uint32_t kFormatBc3Srgb = 78;   // BC3_UNORM_SRGB
inline constexpr std::uint32_t kFormatBc5 = 83;       // BC5_UNORM

}  // namespace echo::codecs

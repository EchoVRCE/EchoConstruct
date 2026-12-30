#pragma once

// CPU decoders for the lightmap block formats (BAKE design 3.1): BC6H_UF16 (GI), BC5_UNORM (AO0/AO1)
// and BC4_UNORM (DirOcc/PunOcc). They reproduce DirectXTex's decoders bit for bit -- bc_codec_tests
// holds them to that on every stock lightmap block and on random blocks of every BC6H mode -- so a
// texel the fitters read back is the texel the reference tools see.
//
// Rows are top-first, width and height multiples of 4, blocks row-major.

#include <span>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::codecs {

// 16 texels, row-major within the block, as fp16 bits. A reserved mode decodes to black.
void decode_bc6h_uf16_block(const u8* block16, u16 out_rgb[16][3]) noexcept;
// 16 texels in [0, 1].
void decode_bc4_unorm_block(const u8* block8, f32 out[16]) noexcept;

// Whole surfaces. BC6H comes back as RGBA16F with A = 1.0 (the BcEncoder input layout), BC5 as
// interleaved RG.
std::vector<u16> decode_bc6h_uf16(std::span<const u8> blocks, u32 width, u32 height);
std::vector<f32> decode_bc5_unorm(std::span<const u8> blocks, u32 width, u32 height);
std::vector<f32> decode_bc4_unorm(std::span<const u8> blocks, u32 width, u32 height);

f32 half_to_float(u16 h) noexcept;
u16 float_to_half(f32 f) noexcept;   // round to nearest even; clamps to the largest finite half

}  // namespace echo::codecs

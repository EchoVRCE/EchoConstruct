#pragma once

// BC7 (DXGI 98/99) block decoding for gathered albedo and emissive textures. Stock ships most of
// its colour textures as BC7. bake_inputs_tests holds it to Pillow's decoder over 4,096 random blocks.

#include <echo_contracts.hpp>

namespace echo::bakes {

// 16 texels, row-major, RGBA8. Reserved mode 8 (no mode bit set) decodes to transparent black.
void decode_bc7_block(const u8* block16, u8 out_rgba[64]) noexcept;

}  // namespace echo::bakes

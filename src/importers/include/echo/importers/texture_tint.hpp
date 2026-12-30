#pragma once
// Route 2: decode any stock texture (streamed mips from packfiles), tint it, re-encode it in its own format
// (MATERIALS_SPLITTER §6.1, §6.8, §8, audit R2-4). FROZEN by packet P0; packet P7m implements it.

#include <echo_contracts.hpp>

#include <functional>
#include <span>
#include <vector>

namespace echo::importers {

// The bytes of one streamed mip of `texture`, read from the corpus packfiles; false when it cannot be found.
using PackfileFetch = std::function<bool(u64 texture, u32 mip, std::vector<u8>& out)>;

// RGBA float per texel, LINEAR for sRGB formats (decoded in linear light), row-major.
struct DecodedMip {
    u32              width{}, height{};
    std::vector<f32> rgba;
};
// Every mip, in TextureBody order (smallest first), with the source's format and alpha kind kept for the encode.
struct DecodedChain {
    u32                     dxgi_format{};
    bool                    bc1_alpha{};   // BC1 with 1-bit alpha in use: the encode must preserve it (R2-4.3)
    std::vector<DecodedMip> mips;
};

Result<DecodedChain> decode_texture(std::span<const u8> header, std::span<const u8> gpu, const PackfileFetch&);
// decode_texture of a body already read (a Document texture, for one).
Result<DecodedChain> decode_texture_body(const model::TextureBody&);

// One mip only: the largest no wider or taller than `max_side` (the 1x1 when none is), decoded as decode_texture
// decodes it. `fetch` is called only when that mip streams, so a small resident mip reads no packfile.
Result<DecodedMip> decode_mip(std::span<const u8> header, std::span<const u8> gpu, const PackfileFetch&, u32 max_side);
// The mip of a Document texture decode_mip would pick at `max_side`; null when it has none.
const model::TextureMip* body_mip(const model::TextureBody&, u32 max_side);
// decode_mip of a Document texture.
Result<DecodedMip> decode_body_mip(const model::TextureBody&, u32 max_side);

// Every mip of a single 2-D stock texture as stored (streamed levels included), smallest first. A Document
// texture holding it ships fully resident, so the game draws it sharp without any streaming list naming it.
Result<model::TextureBody> read_texture_chain(std::span<const u8> header, std::span<const u8> gpu, const PackfileFetch&);

// Recolour when the base's mean saturation exceeds 0.25, else Multiply (R2-4.2).
model::TintMode default_tint_mode(const DecodedChain& base);

// CPU, deterministic: identical inputs give identical bytes. Keeps the format and mip count; alpha is copied.
// `hue` is read only in HueShift mode, where `tint_linear` is not used.
Result<model::TextureBody> tint_texture(const DecodedChain& base, u32 dxgi_format, Rgb tint_linear, model::TintMode mode,
                                        const model::HueShift& hue = {});

// The hue, in degrees, a HueShift reads for a display-space colour (0 for a grey).
f32 hue_degrees(Rgb display);

// tint_texture in HueShift mode. Always pass the BASE map: a shift of a shifted map would move hues twice.
Result<model::TextureBody> hue_shift_texture(const DecodedChain& base, u32 dxgi_format, const model::HueShift& hue);

// Video memory a fully resident body takes; the panel warns above 2048 texels a side and export totals it.
u64 resident_bytes(const model::TextureBody&) noexcept;

}  // namespace echo::importers

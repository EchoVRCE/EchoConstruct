#pragma once

// The AUTHORED half of cgtextureresourceWin10: a Document texture becomes an engine texture.
//
// ★★ THE CODEC ITSELF IS NOT RE-DERIVED. `texture_resource.hpp` decodes and re-encodes the whole
//    12,275-asset bucket byte-exact and its `TextureReader::encode` is the writer. What was missing
//    is the step BEFORE it: turning a `model::TextureBody` into the `TextureResource` that encoder
//    consumes. That is this file, and it is a new one -- texture_resource.cpp is not touched.
//
// ★★★ TWO ORDERINGS LIVE IN ONE RESOURCE AND THEY RUN OPPOSITE WAYS.
//     * The DDS payload stores images LARGEST FIRST: level 0 is the full-resolution surface.
//     * `mip_size[]` and `streamed_mip_asset[]` index FROM THE SMALLEST: D3D level `l` sits at
//       index `total_mips - 1 - l`, so index 0 is the 1x1 tail.
//     `model::TextureBody::mips` follows the SECOND convention ("smallest-mip-first on disk"), so
//     this function reverses when it lays out the payload and does not reverse when it fills the
//     size table. Getting that backwards round-trips byte-exactly and renders a smear -- the corpus
//     says so twice, at 8,416/8,416 and 17,226/17,226 with 0 under the reversed reading.
//     `TextureResource::slot_for_level` is the one place that arithmetic lives; nothing here
//     indexes those arrays by hand.

#include <cstdint>
#include <span>
#include <vector>

#include <echo/codecs/texture_resource.hpp>
#include <echo_contracts.hpp>

namespace echo::codecs {

// The lightmap family: fully resident textures with more than one 2-D surface. Every stock 2-D
// array and 3-D texture has this shape (`lightmap_writer_tests` re-authors all of them), and the
// header mirrors the stock one: gpu_stream = 1, nothing streamed, the DDS size hint covers ONE
// top-level surface, and the payload is 148 + the surfaces.
//
// `surfaces` is the images back to back in DDS order, each exactly `dxgi_image_bytes` of its
// level long; anything else is refused by name.
//
// A 2-D array: `array_size` slices, each its whole chain of `mip_levels` largest first (every
// lightmap is one level: 148 + N * slice). is_array = 1 even when N == 1 (294 stock arrays are
// N == 1 and still carry the flag), DDS dimension TEXTURE2D.
Result<TextureResource> texture_array_resource(std::uint32_t dxgi_format, std::uint32_t width,
                                               std::uint32_t height, std::uint32_t array_size,
                                               std::uint32_t mip_levels,
                                               std::span<const std::uint8_t> surfaces);

// A 3-D texture, one level (no stock volume has more): `depth` z-slices, is_volume = 1, DDS dimension TEXTURE3D with DDSD_DEPTH and
// DDSCAPS2_VOLUME, array_size 1.
Result<TextureResource> texture_volume_resource(std::uint32_t dxgi_format, std::uint32_t width,
                                                std::uint32_t height, std::uint32_t depth,
                                                std::span<const std::uint8_t> surfaces);

// Builds the resource a `TextureReader` can encode. Every mip is RESIDENT: an authored texture has
// no RawTexturePackfile to stream from, so `streamed_mip_asset` is the -1 sentinel throughout and
// `level_is_streamed` answers false for every level.
//
// ★ REFUSES rather than guesses: a format outside the MEASURED footprint table, a mip chain whose
//   dimensions do not halve, and a blob whose length disagrees with the format's own footprint are
//   all named. A texture that is structurally valid and wrongly sized renders a smear.
Result<TextureResource> texture_resource_from_body(const model::TextureBody&);
// Whether every level holds exactly the bytes its size and format ask for, 16384 pixels a side at most. Readers of a
// picture go by the stated size. No levels at all is whole: a changes file leaves recoloured game pictures empty.
bool levels_are_whole(const model::TextureBody&) noexcept;

// The two uncompressed BGRA formats this project authors, and why they are the ones.
//
// ★★ THE ROLE PICKS THE FORMAT; THE FORMAT NEVER TELLS YOU THE ROLE. An _SRGB format means the
//    stored bytes are sRGB-encoded and the sampler decodes them -- it means "this is a colour map",
//    NOT "this is the albedo". A normal map and an emissive map are both colour-space decisions and
//    only one of them is a base colour. The caller decides from the material INPUT NAME the image
//    is bound to, which is the only thing that carries role.
//
// ★ BOTH SHIP. 91 on 3 stock assets and 87 on 7, so the engine demonstrably loads them, and neither
//   needs a block compressor. BC is a memory and bandwidth optimisation and is not a correctness
//   requirement; it is deliberately not in this path yet.
inline constexpr std::uint32_t kFormatBgra8Srgb = 91;   // B8G8R8A8_UNORM_SRGB
inline constexpr std::uint32_t kFormatBgra8Linear = 87; // B8G8R8A8_UNORM

}  // namespace echo::codecs

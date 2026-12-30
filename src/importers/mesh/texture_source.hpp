#pragma once

// A source image becomes a Document texture: mip chain, channel order, and the one decision that
// matters -- which DXGI format the pixels are stored in.
//
// ★★★ THE ROLE PICKS THE ENCODING; THE ENCODING NEVER TELLS YOU THE ROLE. This is the law this
//     project has paid for more than once, and it runs in exactly one direction. An `_SRGB` format
//     means "the stored bytes are sRGB-encoded and the sampler decodes them" -- which is true of a
//     base colour AND of an emissive map AND of an opacity map. It does NOT mean "albedo". So the
//     role is read off the material INPUT NAME the image is bound to (`basecolor`, `normal`,
//     `emissive`, ...), and the format is chosen FROM the role. Reading it the other way round is
//     how a renderer in this tree once bound an emissive map as the surface albedo on 26 batches.

#include <cstdint>

#include <echo_contracts.hpp>

#include "png.hpp"

namespace echo::importers::mesh {

// What an image IS, which is a property of the input that supplies it and of nothing else.
enum class TextureRole {
    Colour,     // sRGB-encoded: base colour, emissive
    NonColour,  // linear: normal, metallic-roughness, occlusion, masks
};

// The role of a material input, by NAME. An input this importer does not recognise is NonColour --
// the conservative direction, because treating a linear map as sRGB double-decodes it into a
// visibly wrong picture, while the reverse merely fails to decode a map nothing samples as colour.
TextureRole role_of_input(std::string_view input_name) noexcept;

// Builds the Document's texture: a full mip chain down to 1x1, stored BGRA8 in the format the role
// picks.
//
// ★ `TextureBody::mips` IS SMALLEST-FIRST -- the frozen contract says so and the resource's own
//   `mip_size[]` table is indexed the same way. The chain is generated largest-to-smallest and then
//   emitted in reverse; the D3D-ordered view is reconstructed by whoever needs it.
//
// ★ THE FILTER RUNS IN LINEAR LIGHT FOR AN sRGB FORMAT. Averaging sRGB bytes directly darkens every
//   mip, which shows as a level that dims with distance rather than blurring.
Result<model::TextureBody> texture_body_from_rgba(const RgbaImage&, TextureRole);

}  // namespace echo::importers::mesh

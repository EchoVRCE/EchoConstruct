#pragma once
// What a material drawn with one (shaderset, element) row carries in the stock game, so an authored
// material can carry the same. The row's pixel shader reads its material constants (matparamcb)
// straight out of the material's property blob: a material without one draws with tint, intensity
// and diffuse intensity 0, which is black whatever the lighting.
//
// Each family is measured over every stock material a stock model draws with that row, the models
// found through every level's static-instance table, or for a movable row through every stock
// dynamic model's own header rows. material_author_tests re-derives the table
// from the corpus and fails on any difference; `material_author_tests <corpus> --emit` prints it.
//   layout       the property handles and blob size most of the row's materials share
//   properties   per blob word, the lower median over the materials with that layout, so every
//                default is a value stock ships rather than an average of several
//   flags        the row's most common flag word; flag_values every word the row carries.
//                Bit 9 is left out of both: it follows the texture map (material_resource.hpp).
//   bindings     the texture map a material on the row starts from: per input the value most of
//                the row's bit-9 stock materials bind, except that an input the element leaves
//                unbound (required_inputs) takes what stock binds on the same input of an unused
//                layer, since the most common value there is some stock surface's own art
//   required_inputs  the element's inputs a material must bind: engineresource 0 and shaderset
//                default textureassetid -1, which read as 0 in the shader when nothing is bound
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <utility>

#include <echo/codecs/material_resource.hpp>

namespace echo::codecs {

struct MaterialFamily {
    std::uint64_t                                             shaderset{};
    std::uint32_t                                             element{};
    std::uint32_t                                             stock_materials{};
    std::uint32_t                                             flags{};
    std::span<const std::uint32_t>                            flag_values;   // ascending
    std::uint32_t                                             min_property_bytes{};
    std::span<const std::uint32_t>                            properties;
    std::span<const std::pair<std::uint64_t, std::uint64_t>>  handles;       // name -> packed SMatPropHandle, signed order
    std::span<const std::pair<std::uint64_t, std::uint64_t>>  bindings;      // input -> texture, signed order
    std::span<const std::uint64_t>                            required_inputs;   // ascending
};

// The rows static models draw with: the candidates when a static draw picks a row.
std::span<const MaterialFamily> material_families();
// The rows only stock dynamic models draw with. Never a candidate for a static draw, but looked up like any other.
std::span<const MaterialFamily> movable_material_families();
// Either table's family for exactly that row.
const MaterialFamily* material_family(std::uint64_t shaderset, std::uint32_t element);

// The shader inputs a family binds a tangent-space normal map through.
bool is_normal_map_input(std::uint64_t input_name);
// The shader inputs that carry a surface data map (metal, roughness and friends packed in channels).
bool is_data_map_input(std::uint64_t input_name);

std::uint64_t pack_prop_handle(const MatPropHandle&);

// Flag bits a row's shaders do not depend on, so a material may differ from the row's stock words in them. The PC
// renderer reads the word (CGMaterial +0x1C) for bit 1, which adds a shadow pass drawn with the engine's own
// depth-only material, and bit 13, which only makes the props buffer and
// SetPropertyValue dynamic. Bits 0, 2, 3 and 14 are bake inputs (DoubleSided,
// GIOccluder, GIReceiver, GIUseNormalMap) the runtime never reads. See QUESTNEXT.md Session 16.
inline constexpr std::uint32_t kRowFreeFlagBits = 0x1u | 0x2u | 0x4u | 0x8u | 0x2000u | 0x4000u;

struct MaterialRefusal {
    std::string code;
    std::string message;
};

// Why a material drawn with `family` would not draw as stock does: a property blob shorter than
// every stock material's on the row (empty included), a flag word the row never carries outside
// kRowFreeFlagBits, bit 9
// disagreeing with the texture map, or material_inputs_refusal. nullopt when it passes; every
// stock material does.
std::optional<MaterialRefusal> material_constants_refusal(const MaterialResource&, const MaterialFamily&);

// EXPORT.MODEL.MATERIAL_INPUTS: one of the row's required_inputs is missing from the texture map,
// or bit 9 is clear so the engine never looks in it.
std::optional<MaterialRefusal> material_inputs_refusal(const MaterialResource&, const MaterialFamily&);

}  // namespace echo::codecs

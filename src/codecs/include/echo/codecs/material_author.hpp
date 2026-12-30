#pragma once
// The AUTHORED half of CGMaterialResourceWin10: an editor material (model::MaterialBody) becomes the
// file the engine loads under the material's name, the name the mesh's material table lists.
//
// What the engine reads from it for a world prop (material_resource.hpp, shaderset_link.hpp):
//   * flags bit 9 plus the +336 map: each shader input the shaderset marks overridable
//     (engineresource == 0) takes the texture this map names for that input;
//   * material_type and blend_mode, the pass selector.
//   * the property blob, which the row's pixel shader reads as its material constants. It is the
//     row's stock family (material_family.hpp) with only the author's fields set: tint from the
//     base colour, metallic and roughness when no data texture carries them, the normal map
//     switched on exactly when one is bound, and last the body's own params (never basecolor.tint). Without a family (a material nothing draws) the blob
//     is empty, which the export refuses for any material a model draws.
// Every other word is the value the stock `generic` class carries.
#include <cstdint>
#include <functional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include <echo/codecs/material_family.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo_contracts.hpp>

namespace echo::codecs {

inline constexpr std::uint32_t kMaterialOverridesTextures = 0x200;
inline constexpr std::uint32_t kMaterialUnk32Bits = 0xBF800000u;   // -1.0f on 1,713/1,713
inline constexpr std::uint32_t kMaterialTableFlags = 1;            // every stock descriptor
inline constexpr std::uint64_t kMaterialTableGrow = 32;            // every stock descriptor
inline constexpr std::uint16_t kMaterialTypeOpaque = 1;

// `bindings` is the material's texture map already resolved to names: (shader input, texture
// resource name). Order does not matter; the CMap is written sorted as the engine reads it.
MaterialResource material_resource_from_body(const model::MaterialBody&, std::span<const std::pair<u64, u64>> bindings,
                                             const MaterialFamily* family);

// Why body.params do not apply over the blob material_resource_from_body builds (MAT.PARAM.*); ok when
// they all do. A refused set is applied not at all, so the material authors with its family's values.
Status authored_params_status(const model::MaterialBody&, std::span<const std::pair<u64, u64>> bindings, const MaterialFamily* family);

std::vector<u8> author_material(const model::MaterialBody&, std::span<const std::pair<u64, u64>> bindings,
                                const MaterialFamily* family);

// `body` made to author as the family's own stock material: no textures of its own (bit 9 and the
// map then follow the family's bindings), no authored metallic or roughness, the family's tint.
// Must-fail look_from_scalars (MATERIALS v2.1 N1): derive the look from the body's values again, not from `look`.
inline bool g_mutant_look_from_scalars = false;
model::MaterialBody wear_stock_family(model::MaterialBody body, const MaterialFamily& family);

// The (shaderset, element) rows the Document's static-instance table draws `material` with: each
// mesh's submesh i draws with row i of its model's run. Empty when no placed mesh draws it.
std::vector<std::pair<u64, u32>> document_material_rows(const model::Document&, ResourceId material);

// Reads a game file by (type hash, key) into `out`; false when the game files do not hold it.
using StockFileRead = std::function<bool(u64 type, u64 key, std::vector<u8>& out)>;

// The (shaderset, element) rows the level's stock models draw each material with. A made-unique copy
// draws its root's rows with its own copy materials.
std::unordered_map<u64, std::vector<std::pair<u64, u32>>> stock_model_rows(const model::Document&, const StockFileRead&);

// The family of the first row that draws `material`; nullptr when none does or the row has none.
// A converted stock material keeps its stock key, so stock models draw it: with `stock` its rows
// come from them, as the export reads them.
const MaterialFamily* document_material_family(const model::Document&, ResourceId material, const StockFileRead* stock = nullptr);

}  // namespace echo::codecs

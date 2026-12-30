#pragma once
// The platform seam (F11 §4.11, I-4). The material model is the same on PC and Quest: layout, blend and mattype
// tables, binding by input name, and rad_hash keys. So a Document stores keys, passes, handle values and texture
// SOURCES; only lowering picks a platform's type names and texture formats, through this header.
//
// Existing literals left as they are (D7), for the Quest packet to route through type_name: 135 files spell a
// "...Win10" type name (`grep -rlE 'Win10"' src`). The material and texture path ones are
// assembler/material_stage.cpp, assembler/texture_stage.cpp, assembler/mesh_stage.cpp,
// codecs/material_author.cpp, codecs/material_resource.cpp, importers/palette_index.cpp,
// importers/resource_catalog.cpp, renderer/material_scene.cpp, shell-ui/controller_materials.cpp,
// shell-ui/controller_material_slots.cpp, shell-ui/document_providers.cpp, bakes/bake_inputs.cpp.
// New code adds none: it calls type_name.
#include <string_view>

#include <echo/codecs/material_params.hpp>
#include <echo_contracts.hpp>

namespace echo::codecs {

enum class Platform : u8 { Win10 };

enum class AssetType : u8 { Material, MeshList, StaticInstance, InstancedModel, Scene };

constexpr std::string_view type_name(Platform, AssetType type) noexcept {
    switch (type) {
        case AssetType::Material: return "CGMaterialResourceWin10";
        case AssetType::MeshList: return "CGMeshListResourceWin10";
        case AssetType::StaticInstance: return "CGStaticInstanceResourceWin10";
        case AssetType::InstancedModel: return "CGInstancedModelResourceWin10";
        case AssetType::Scene: return "CGSceneResourceWin10";
    }
    return {};
}

}  // namespace echo::codecs

namespace echo::importers {

// The DXGI format a texture source lowers to for `role` on a slot the stock census gives `census_format` (0 when the
// census never saw the slot). Win10: the census format, else the role default (colour and emission BC7 sRGB,
// opacity BC4, other data BC7). 0 = no format can be chosen: a normal map off the census has no default (X3).
constexpr u32 target_texture_format(codecs::Platform, codecs::InputRole role, u32 census_format) noexcept {
    constexpr u32 kBc4 = 80, kBc7 = 98, kBc7Srgb = 99;
    if (census_format != 0) return census_format;
    switch (role) {
        case codecs::InputRole::Albedo:
        case codecs::InputRole::Emissive: return kBc7Srgb;
        case codecs::InputRole::Opacity: return kBc4;
        case codecs::InputRole::Normal: return 0;
        default: return kBc7;
    }
}

}  // namespace echo::importers

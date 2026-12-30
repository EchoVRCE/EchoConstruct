#pragma once
// MATED P3 (frozen by seam S0): tiling, offset, rotation and scroll for a material, through the base's own
// uvtransform groups (Shader channel) or the UV0 of imported meshes drawing it (Mesh channel); never both.
// Linked tiling is RELATIVE to the base stock material's own values: each group = stock group composed with the
// linked transform, so a detail normal authored at 8x stays 8x the colour map's tiling. Design: section 4.3.4.
#include <ui/controller.hpp>

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace echo::ui {
struct UvTransform {
    f32 tile_u{1.f}, tile_v{1.f}, offset_u{}, offset_v{}, rotation_deg{}, scroll{};
    bool operator==(const UvTransform&) const = default;
};
inline constexpr f32 kMinTile = .01f, kMaxTile = 256.f;
// Shader channel: (tile x stock.tile, offset + stock.offset, scroll + stock.scroll); rotation is not used.
UvTransform compose_linked(const UvTransform& stock, const UvTransform& linked) noexcept;
enum class UvChannel : u8 { Shader, Mesh, None };
struct UvGroupValue {
    std::string prefix, label;   // "layer0.uvtransform", "Colour, bump and surface maps"
    UvTransform value;           // as the material holds it now (absolute)
    UvTransform stock;           // the base stock material's value (absolute)
    bool overridden{};           // set on its own (set_material_uv_group); linked edits leave it alone
    bool previewed{};            // the editor's preview samples through it
};
struct MaterialUv {
    UvTransform linked;                  // Shader: relative to stock; Mesh: the parts' transform
    std::vector<UvGroupValue> groups;    // Shader channel only, layer0.uvtransform first
};
struct UvPlan {
    UvChannel channel{UvChannel::None};
    std::vector<std::pair<ResourceId, u32>> mesh_parts;   // Mesh: imported parts drawing the material
    u32  stock_users{};                                   // Mesh: game props that stay untiled
    bool rotation{}, scroll{};                            // what the channel can do
    std::string why;                                      // None, or the Mesh channel's limits
};
UvPlan     material_uv_plan(const EditorController&, ResourceId material);
MaterialUv material_uv(const EditorController&, ResourceId material);
// One undo entry, or joins the open material gesture. Shader: every group not overridden becomes
// compose_linked(stock, linked). Mesh: the parts' UV0 is rewritten from their recorded transform, never compounded.
Status set_material_uv(EditorController&, ResourceId material, const UvTransform& linked);
// Shader channel only: one group, absolute; it stays `overridden` until reset_material_uv_group.
Status set_material_uv_group(EditorController&, ResourceId material, std::string_view prefix, const UvTransform& absolute);
Status reset_material_uv_group(EditorController&, ResourceId material, std::string_view prefix);
inline bool g_mutant_uv_compound      = false;   // must-fail: the new transform is applied over the old one
inline bool g_mutant_uv_both_channels = false;   // must-fail: a Shader-channel material also rewrites mesh UVs
inline bool g_mutant_uv_absolute_link = false;   // must-fail: linked tiling writes absolute values over stock detail scales
inline bool g_mutant_uv_linked_unkept = false;   // must-fail: a material whose every group is set on its own reads linked tiling as identity
inline bool g_mutant_uv_linked_no_before = false;   // must-fail: a tiling write keeps no record of the values it replaced, so undo finds none
}  // namespace echo::ui

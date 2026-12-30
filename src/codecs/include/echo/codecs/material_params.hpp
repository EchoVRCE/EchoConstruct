#pragma once
// Material properties, colour and glow routes, params apply and lowering (MATERIALS_SPLITTER §6.1, §8).
// FROZEN by packet P0; packet P1 implements it (material_params.cpp).

#include <echo/codecs/material_family.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/codecs/vertex_colour_use.hpp>
#include <echo_contracts.hpp>

#include <array>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace echo::codecs {

// §6.1, in this order; route 4 is the residue. None only when route 4 refuses (R2-1).
enum class Route : u8 { None, Handle, TextureTint, ColourSource, Convert };
struct RouteChoice {
    Route       route{Route::None};
    Symbol64    handle_or_input{};   // the param handle (route 1) or the shader input whose map is tinted (route 2)
    std::string why;                 // one plain sentence; for None, the refusal the census prints
};
struct MaterialRoutes { RouteChoice colour, glow_colour, glow_strength; };

// "Change applies to" (§6.2). Milestone 1 offers Everywhere only; P3b adds OnlySelected.
enum class EditScope : u8 { Everywhere, OnlySelected };

// A material as the editor addresses it: a stock key, or a Document resource (a MaterialBody or MaterialEdit).
struct MaterialRef {
    u64                       stock{};
    std::optional<ResourceId> document;
    bool operator==(const MaterialRef&) const = default;
};

enum class InputRole : u8 { Unknown, Albedo, Normal, Surface, Emissive, Opacity };
// One shader input of the row a material draws with.
struct ShaderInputInfo {
    Symbol64  name{};
    InputRole role{InputRole::Unknown};
    bool      overridable{};       // F11: bit 9 plus a binding can replace its map
    u64       element_default{};   // the element's own texture for this input; 0 when it has none (R2-4)
};

// Where route 2 takes the map it tints (R2-4): the material's binding, else the element default.
enum class TintBaseSource : u8 { None, Binding, ElementDefault };
struct TintBase {
    u64            texture{};
    TintBaseSource source{TintBaseSource::None};
};

// ColourGuess: a handle no curated row names that the shader reads as a colour or whose values could be one;
// the panel lists it under Colors with a picker and mirrors the raw row, read-only, under Advanced.
enum class PropertyControl : u8 { Colour, Strength, Slider, ReadOnly, Advanced, ColourGuess };
// One row of the Material panel (§6.1 Controls).
struct PropertyInfo {
    Symbol64           name{};
    std::string        label;              // "Colour", "Glow strength", or the reflected/hex name in Advanced
    PropertyControl    control{PropertyControl::Advanced};
    u8                 count{};            // floats in the handle, 1..4
    std::array<f32, 4> value{};            // LINEAR, as stored
    f32                min{}, max{};
    bool               log_scale{};
    std::string        read_only_reason;   // non-empty: shown greyed with this sentence
    std::string        raw_label;          // the handle's reflected or hex name, for Advanced and tooltips
    std::string        hint;               // ColourGuess: one sentence on why it is offered as a colour
};

// A Document texture resource's key, for lowering `MaterialEditBody::textures`; nullopt when it has none.
using TextureNameOf = std::function<std::optional<u64>(ResourceId)>;

MaterialRoutes material_routes(const MaterialResource&, const MaterialFamily*, std::span<const ShaderInputInfo> row_inputs,
                               ColourUse row_colour);
Result<TintBase> tint_base_texture(const MaterialResource&, const ShaderInputInfo& input);
std::vector<PropertyInfo> material_properties(const MaterialResource&, const MaterialFamily*);
std::optional<std::array<f32, 4>> read_param(const MaterialResource&, Symbol64);
bool   material_is_dynamic(const MaterialResource&) noexcept;   // MAT.DYNAMIC, flags bit 13 (F2)
// A finite value outside a curated property's range is clamped into it (Info MAT.PARAM.CLAMPED); a value that is not a
// number refuses MAT.PARAM.RANGE.
Status apply_material_params(MaterialResource&, std::span<const model::MaterialParam>);
inline bool g_mutant_param_range_refused = false;   // must-fail: an out-of-range value refuses instead of clamping
Result<std::vector<u8>> lower_material_edit(const model::MaterialEditBody&, std::span<const u8> stock, const TextureNameOf&);

}  // namespace echo::codecs

#pragma once
// Route 4: a stock material becomes an authored MaterialBody on the closest capable family row
// (MATERIALS_SPLITTER §6.1, §8, audit R2-1). FROZEN by packet P0; packet P1c implements it.

#include <echo/codecs/material_family.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/codecs/mesh_resource.hpp>
#include <echo/codecs/vertex_colour_use.hpp>
#include <echo_contracts.hpp>

#include <array>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace echo::codecs {

// R2-1(b): the refusal when no capable row's VS reads only what every draw's vertices provide. The route is
// then Route::None and the census counts it.
inline constexpr std::string_view kConvertNoCompatibleRow = "MAT.CONVERT.NO_COMPATIBLE_ROW";
inline constexpr std::string_view kConvertNoCompatibleRowSentence = "This material's mesh can't use a colourable shader.";
// No capable row reads the baked lighting the way the material's own rows do; converting would stop the level baking.
inline constexpr std::string_view kConvertGiEncoding = "MAT.CONVERT.GI_ENCODING";
// The best target has no slot for some of the stock maps; the conversion runs only when the caller accepts that.
inline constexpr std::string_view kConvertDropsMaps = "MAT.CONVERT.DROPS_MAPS";

struct ShadersetRowKey {
    u64 shaderset{};
    u32 element{};
    bool operator==(const ShadersetRowKey&) const = default;
};

// The vertex elements one draw provides: every draw of every model that uses the material is listed (R2-1a).
struct DrawVertexLayout {
    u64                            model{};
    u32                            draw{};
    std::vector<MeshVertexElement> elements;
    ShadersetRowKey                row;   // the run row the draw uses now
};

using VsInputsOf = std::function<Result<std::vector<VertexInputElement>>(const ShadersetRowKey&)>;

struct ConvertRequest {
    const MaterialResource*           stock{};
    Symbol64                          stock_key{};
    std::array<u8, 32>                stock_sha{};
    bool                              need_glow{};
    bool                              glow_follows_texture{};   // else the emissive map is the stock common_white
    std::span<const DrawVertexLayout> draws;
};

struct ConvertPlan {
    ShadersetRowKey                  target;
    Symbol64                         converted_from{};
    std::array<u8, 32>               converted_from_sha{};
    std::vector<std::pair<u64, u64>> bindings;        // target input -> texture, carried by role; defaults filled
    std::vector<std::pair<u64, u64>> dropped;         // stock input -> texture with a carryable role the target has no slot for
    u8                               gi_slices{};     // row_gi_slices of the target, equal to the replaced rows'
    Vec4                             bakecolor{};     // the stock tint if present, else white
    std::vector<u64>                 models_changed;  // whose static-instance run rows switch to `target`
    std::string                      sentence;        // whether the shader changes, and on how many models
};

// The R2-1 gate: the first element `reads` needs that `provided` lacks (by usage, index and format class), or
// nullopt when the draw satisfies the row.
std::optional<VertexInputElement> first_missing_input(std::span<const VertexInputElement> reads,
                                                      std::span<const MeshVertexElement> provided);

// Refuses with kConvertNoCompatibleRow when no family qualifies for every draw in the request, and with
// kConvertGiEncoding when the draws' rows disagree on row_gi_slices or no qualifying family matches it. Among the
// families left, the one carrying the most stock maps wins, so a target that keeps every map is always preferred.
Result<ConvertPlan> plan_conversion(const ConvertRequest&, std::span<const MaterialFamily> families, const VsInputsOf&);
// Sets converted_from, converted_from_sha and the carried stock maps (stock_textures) from the plan.
model::MaterialBody convert_material(const MaterialResource& stock, const ConvertPlan&);

}  // namespace echo::codecs

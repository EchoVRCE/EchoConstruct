#pragma once
// GOALFLASH-R GF-2: a material's colour and real shader parameters by name, each marked emissive by the rule in
// data/materials/emissive_params.tsv. A parameter whose name is unknown is left out, so no list ever shows a hex id.

#include <echo/codecs/material_law.hpp>
#include <echo/codecs/material_params.hpp>
#include <echo_contracts.hpp>

#include <array>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::codecs {

// A parameter whose name contains any of `words` (case ignored) is an emissive one. A material glows now when the
// brightest channel of what it emits (material_emission) is above `lit_above`. `flash_fallback` names, in order, the
// tints Goal flash blinks on a material whose emission the law does not split into a tint it lists. `flash_first` names,
// in order, colour parameters that, when a material lists one under any name, are its only flash parameter.
struct EmissiveRule {
    std::vector<std::string> words;
    f32                      lit_above{};
    std::vector<std::string> flash_fallback;
    std::vector<std::string> flash_first;
};
// Reads `tsv` (word, flash_fallback and flash_first rows) and emissive_lit.tsv beside it for lit_above.
Result<EmissiveRule> load_emissive_rule(const std::filesystem::path& tsv);
bool is_emissive(const EmissiveRule&, std::string_view parameter_name);
bool glows_now(const EmissiveRule&, Vec3 emission);

struct ShaderParam {
    std::string        name;
    Symbol64           symbol{};
    u8                 count{};    // 1 for a real, 3 or 4 for a colour
    std::array<f32, 4> value{};    // the material's authored value, LINEAR
    bool               emissive{};
};
// The parameter's name for its symbol; empty when no name is known.
using ParamNameOf = std::function<std::string_view(u64)>;
// `properties` as material_properties lists them. Shader switches and 2-float handles are not offered: no set-property node takes them.
std::vector<ShaderParam> named_shader_params(std::span<const PropertyInfo> properties, const EmissiveRule&, const ParamNameOf&);

// What Goal flash blinks on a material: the first `flash_first` colour it lists (any parameter, glowing or not), else
// the emissive tints among `params` whose law term is above lit_above (taken at intensity 1
// when the material is dark), else the first flash_fallback tint the material lists. Empty when it lists none of them.
std::vector<Symbol64> flash_parameters(std::span<const ShaderParam> params, const MaterialEmissionTerms&, const EmissiveRule&);

}  // namespace echo::codecs

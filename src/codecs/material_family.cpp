#include <echo/codecs/material_family.hpp>

#include <algorithm>
#include <cstdio>

#include <echo_contracts.hpp>

namespace echo::codecs {

const MaterialFamily* material_family(std::uint64_t shaderset, std::uint32_t element) {
    for (const std::span<const MaterialFamily> table : {material_families(), movable_material_families()}) {
        for (const MaterialFamily& f : table) {
            if (f.shaderset == shaderset && f.element == element) return &f;
        }
    }
    return nullptr;
}

bool is_normal_map_input(std::uint64_t input_name) {
    for (const char* token : {"normal_map", "normalmap_map", "composite_normals", "normalmap"}) {
        const std::string t(token);
        if (input_name == static_cast<std::uint64_t>(rad_hash(t)) || input_name == static_cast<std::uint64_t>(rad_hash("shading_" + t))) {
            return true;
        }
        for (int layer = 0; layer < 4; ++layer) {
            if (input_name == static_cast<std::uint64_t>(rad_hash("layer" + std::to_string(layer) + "_" + t))) return true;
        }
    }
    return false;
}

bool is_data_map_input(std::uint64_t input_name) {
    for (const char* token : {"specular_map", "composite_specular", "specmap", "composite_components"}) {
        const std::string t(token);
        if (input_name == static_cast<std::uint64_t>(rad_hash(t)) || input_name == static_cast<std::uint64_t>(rad_hash("shading_" + t))) {
            return true;
        }
        for (int layer = 0; layer < 4; ++layer) {
            if (input_name == static_cast<std::uint64_t>(rad_hash("layer" + std::to_string(layer) + "_" + t))) return true;
        }
    }
    return false;
}

std::uint64_t pack_prop_handle(const MatPropHandle& h) {
    return std::uint64_t{h.offset} | (std::uint64_t{h.size} << 32) | (std::uint64_t{h.colorspace} << 48);
}

std::optional<MaterialRefusal> material_constants_refusal(const MaterialResource& m, const MaterialFamily& family) {
    char row[64];
    std::snprintf(row, sizeof row, "%016llX/%u", static_cast<unsigned long long>(family.shaderset), family.element);
    const std::size_t bytes = m.properties.size() * 4;
    if (bytes < family.min_property_bytes) {
        return MaterialRefusal{"EXPORT.MODEL.MATERIAL_CONSTANTS",
                               "its property blob holds " + std::to_string(bytes) + " bytes, but every stock material drawn with row " +
                                   row + " holds at least " + std::to_string(family.min_property_bytes) +
                                   "; the shader would read its constants as 0 and draw it black."};
    }
    const std::uint32_t flags = m.flags & ~0x200u;
    const auto          coupled = [](std::uint32_t w) { return w & ~kRowFreeFlagBits; };
    if (std::none_of(family.flag_values.begin(), family.flag_values.end(), [&](std::uint32_t v) { return coupled(v) == coupled(flags); })) {
        char word[16];
        std::snprintf(word, sizeof word, "0x%X", flags);
        return MaterialRefusal{"EXPORT.MODEL.MATERIAL_FLAGS", std::string("its flag word ") + word +
                                                                  " (bits 0-3, 9, 13 and 14 aside) is not one any stock material drawn with row " + row + " carries."};
    }
    if (m.overrides_textures() != !m.texture_bindings.empty()) {
        return MaterialRefusal{"EXPORT.MODEL.MATERIAL_FLAGS",
                               "its flag bit 9 disagrees with its texture map, which every stock material keeps in step."};
    }
    return material_inputs_refusal(m, family);
}

std::optional<MaterialRefusal> material_inputs_refusal(const MaterialResource& m, const MaterialFamily& family) {
    if (family.required_inputs.empty()) return std::nullopt;
    char row[64];
    std::snprintf(row, sizeof row, "%016llX/%u", static_cast<unsigned long long>(family.shaderset), family.element);
    if (!m.overrides_textures()) {
        return MaterialRefusal{"EXPORT.MODEL.MATERIAL_INPUTS",
                               "its flag bit 9 is clear, so the engine binds none of the " + std::to_string(family.required_inputs.size()) +
                                   " inputs row " + row + " leaves unbound and the shader reads them as 0."};
    }
    for (std::uint64_t input : family.required_inputs) {
        const bool bound = std::any_of(m.texture_bindings.begin(), m.texture_bindings.end(), [&](const auto& b) { return b.first == input; });
        if (!bound) {
            char name[24];
            std::snprintf(name, sizeof name, "%016llX", static_cast<unsigned long long>(input));
            return MaterialRefusal{"EXPORT.MODEL.MATERIAL_INPUTS",
                                   std::string("its texture map lacks input ") + name + ", which row " + row +
                                       " leaves unbound; the shader would read it as 0 (" + std::to_string(m.texture_bindings.size()) +
                                       " bound, " + std::to_string(family.required_inputs.size()) + " required)."};
        }
    }
    return std::nullopt;
}

}  // namespace echo::codecs

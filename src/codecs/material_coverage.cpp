#include <echo/codecs/material_coverage.hpp>

#include <echo/codecs/material_family.hpp>
#include <echo/codecs/shader_input_vocabulary.hpp>

#include <algorithm>

namespace echo::codecs {

const MaterialCoverage* material_coverage(u64 material) {
    const std::span<const MaterialCoverage> rows = material_coverage();
    const auto at = std::lower_bound(rows.begin(), rows.end(), material, [](const MaterialCoverage& r, u64 k) { return r.material < k; });
    return at != rows.end() && at->material == material ? &*at : nullptr;
}

InputRole shader_input_role(u64 input_name) noexcept {
    if (is_normal_map_input(input_name)) return InputRole::Normal;
    if (is_data_map_input(input_name)) return InputRole::Surface;
    static const u64 layer0_emissive_map = static_cast<u64>(rad_hash("layer0_emissive_map"));
    const ShaderInputName n = classify_shader_input_name(input_name);
    if (n.emissive || input_name == layer0_emissive_map) return InputRole::Emissive;
    if (n.role == ShaderInputRole::BaseColour && (!n.layer_indexed || n.layer == 0)) return InputRole::Albedo;
    return InputRole::Unknown;
}

}  // namespace echo::codecs

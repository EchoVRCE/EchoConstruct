#include <echo/codecs/movable_look.hpp>

#include <echo/codecs/material_author.hpp>
#include <echo/codecs/material_conform.hpp>
#include <echo/codecs/material_family.hpp>

#include <algorithm>
#include <bit>
#include <iterator>
#include <span>
#include <utility>

namespace echo::codecs {
namespace {

constexpr u16 kMaterialTypeOpaqueRow = kMaterialTypeOpaque, kTypeCutout = 10;
constexpr u16 kBlendAdd = 1, kBlendAddAlpha = 8, kBlendDualSource = 12;

// Stock movable rows whose vertex shader reads what every model of ours has. Each lit table holds the smaller ones whole.
constexpr MovableHost kPlain{{0x1DBECD1EA93FC573ull, 0}, kMaterialTypeOpaqueRow, 0};
constexpr MovableHost kGlowing{{0x991038750E30A761ull, 0}, kMaterialTypeOpaqueRow, 0};
constexpr MovableHost kLayered{{0x7222DC95F45942CBull, 0}, kMaterialTypeOpaqueRow, 0};
constexpr MovableHost kCutout{{0xEF7BCA9CB95876E1ull, 3}, kTypeCutout, 0};
constexpr MovableHost kSeeThrough{{0x5D7C65D73168C081ull, 0}, 2, kBlendDualSource};
constexpr MovableHost kGlowAdd{{0x750AF616F25DB9B9ull, 0}, 2, kBlendAdd};
constexpr MovableHost kGlowAddAlpha{{0x34C9B5498BAD11DDull, 0}, 2, kBlendAddAlpha};
constexpr MovableHost kGlowAlpha{{0xC57EEAA2C23AC029ull, 0}, 15, 7};

struct OwnShaderMaps {
    u64 material, albedo, normal, surface, emissive;
};
// The layer 0 maps in the shader rows that stock's fixed models draw each material without settings with, sorted by
// material; 0 where the rows have none. Measured over the static-instance table of every level.
constexpr OwnShaderMaps kOwnShaderMaps[] = {
#include "own_shader_maps.inc"
};

u64 key(std::string_view name) { return static_cast<u64>(rad_hash(name)); }

const MaterialFamily* family_of(const MovableHost& host) { return material_family(host.row.shaderset, host.row.element); }

bool binds(const MaterialResource& m, std::string_view input) {
    return std::ranges::any_of(m.texture_bindings, [&](const auto& b) { return b.first == key(input); });
}

void add_own_shader_maps(MaterialResource& m, u64 base) {
    const auto at = std::ranges::lower_bound(kOwnShaderMaps, base, {}, &OwnShaderMaps::material);
    if (at == std::end(kOwnShaderMaps) || at->material != base) return;
    const std::pair<std::string_view, u64> maps[] = {{"layer0_basecolor_map", at->albedo}, {"layer0_normalmap_map", at->normal},
                                                     {"layer0_specular_map", at->surface}, {"layer0_emissive_map", at->emissive}};
    for (const auto& [input, texture] : maps)
        if (texture != 0 && !binds(m, input)) m.texture_bindings.emplace_back(key(input), texture);
}

// Layer 0's maps under the names the movable rows bind them by.
void rename_layer0_maps(MaterialResource& m) {
    constexpr std::pair<std::string_view, std::string_view> kSpellings[] = {
        {"layer0_albedo_map", "layer0_basecolor_map"},   {"layer0_composite_diffuse", "layer0_basecolor_map"},
        {"layer0_normal_map", "layer0_normalmap_map"},   {"layer0_composite_normals", "layer0_normalmap_map"},
        {"layer0_composite_specular", "layer0_specular_map"},
    };
    for (const auto& [own, row] : kSpellings)
        for (auto& [input, texture] : m.texture_bindings)
            if (input == key(own) && !binds(m, row)) input = key(row);
}

std::size_t settings_lost(const MaterialResource& m, const MovableHost& host) {
    const MaterialFamily* family = family_of(host);
    if (family == nullptr) return m.prop_handles.size() + 1;
    return static_cast<std::size_t>(std::ranges::count_if(m.prop_handles, [&](const auto& own) {
        return std::ranges::none_of(family->handles, [&](const auto& row) { return row.first == own.first; });
    }));
}

MovableHost pick_host(const MaterialResource& m) {
    // A material with settings binds a map to every input there is, drawn or not: its settings tell what it draws.
    const bool own_shader = has_own_shader(m);
    const bool lit = own_shader ? binds(m, "layer0_basecolor_map") : m.find_property(key("layer0.basecolor.tint")) != nullptr;
    const bool glows = own_shader ? binds(m, "layer0_emissive_map") : m.find_property(key("layer0.emissive.intensity")) != nullptr;
    if (material_type_is_transparent(m.material_type)) {
        if (lit || !glows) return kSeeThrough;
        const EngineBlendState blend = engine_blend_state(m.blend_mode).value_or(EngineBlendState{});
        constexpr u8 kSrcAlpha = 4, kInvSrcAlpha = 5;
        if (blend.dst == kInvSrcAlpha) return kGlowAlpha;
        return blend.src == kSrcAlpha ? kGlowAddAlpha : kGlowAdd;
    }
    if (m.material_type == kTypeCutout) return kCutout;
    MovableHost best = glows ? kGlowing : kPlain;
    for (const MovableHost& host : {kGlowing, kLayered})
        if (settings_lost(m, host) < settings_lost(m, best)) best = host;
    return best;
}

void set_words(MaterialResource& m, std::string_view name, std::span<const u32> words) {
    const MatPropHandle* h = m.find_property(key(name));
    if (h == nullptr || h->offset / 4 + h->size / 4 > m.properties.size()) return;
    std::copy_n(words.begin(), std::min<std::size_t>(words.size(), h->size / 4), m.properties.begin() + h->offset / 4);
}

// Every setting both tables have, switches included: they mean the same by name on every stock row.
void copy_settings(const MaterialResource& from, MaterialResource& to) {
    for (const auto& [name, h] : from.prop_handles) {
        const MatPropHandle* at = to.find_property(name);
        if (at == nullptr || at->size != h.size || (h.offset + h.size) / 4 > from.properties.size() || (at->offset + at->size) / 4 > to.properties.size()) continue;
        std::copy_n(from.properties.begin() + h.offset / 4, h.size / 4, to.properties.begin() + at->offset / 4);
    }
}

}  // namespace

bool has_own_shader(const MaterialResource& m) { return m.class_symbol == ~u64{0} || m.prop_handles.empty(); }

MovableHost movable_host(u16 material_type, u16 blend_mode, bool glows) {
    if (material_type_is_transparent(material_type)) return kSeeThrough;
    if (material_type == kTypeCutout || engine_blend_state(blend_mode).value_or(EngineBlendState{}).alpha_to_coverage) return kCutout;
    return glows ? kGlowing : kPlain;
}

std::optional<MovableLook> movable_look(u64 base, const MaterialResource& material) {
    const bool own_shader = has_own_shader(material);
    MaterialResource named = material;
    if (!material.overrides_textures()) named.texture_bindings.clear();
    rename_layer0_maps(named);
    if (own_shader) add_own_shader_maps(named, base);

    MovableLook out;
    out.host = pick_host(named);
    const MaterialFamily* family = family_of(out.host);
    if (family == nullptr) return std::nullopt;
    Result<MaterialConform> conformed = conform_material_to_family(named, *family);
    if (!conformed.has_value()) return std::nullopt;
    out.material = std::move(conformed.value().resource);
    copy_settings(named, out.material);
    if (own_shader && binds(named, "layer0_emissive_map")) {
        const u32 on = 1u;
        set_words(out.material, "layer0.emissive.enabled", {&on, 1});
        const auto glow = [&](std::string_view own, std::string_view row, std::size_t count) {
            const MatPropHandle* h = material.find_property(key(own));
            std::vector<f32> value = h != nullptr ? material.property_floats(*h) : std::vector<f32>{};
            value.resize(count, 1.f);
            std::vector<u32> words;
            for (const f32 v : value) words.push_back(std::bit_cast<u32>(v));
            set_words(out.material, row, words);
        };
        glow("layer0_emissive_intensity", "layer0.emissive.intensity", 1);
        glow("layer0_emissive_tint_color", "layer0.emissive.tint", 3);
    }
    out.material.material_type = out.host.material_type;
    out.material.blend_mode = out.host.blend_mode;
    out.nearest = own_shader || settings_lost(material, out.host) != 0 || material.blend_mode != out.host.blend_mode;
    return out;
}

}  // namespace echo::codecs

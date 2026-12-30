#include "material_look.hpp"

#include <algorithm>
#include <string>
#include <tuple>
#include <unordered_map>

#include <echo/codecs/material_resource.hpp>

namespace echo::quest {

namespace {

constexpr u32 kLayers = 4;

struct NamedPicture { std::string_view name, neutral; };

constexpr NamedPicture kLayerPictures[] = {
    {"basecolor_map", "common_white"},      {"albedo_map", "common_white"},
    {"composite_diffuse", "common_white"},              {"emissive_map", "common_black"},
    {"emissive_map2", "common_black"},                  {"rimlighting_map", "common_black"},
    {"rimlighting_map2", "common_black"},               {"rim_map", "common_black"},
    {"opacity_map", "common_white"},                    {"alpha_map", "common_white"},
    {"transmittance_map", "common_white"},              {"height_occlusion_map", "common_white"},
    {"specular_map", "common_black"},                   {"composite_specular", "common_black"},
    {"composite_components", "common_white"},           {"normal_map", "common_nml"},
    {"normalmap_map", "common_nml"},                    {"composite_normals", "common_nml"},
    {"flowmap_map", "common_flw"},                      {"flow_map", "common_flw"},
    {"layerblend_blendmask", "common_black"},           {"blend_mask", "common_black"},
};

// The player body's shader family, which names its slots without a layer.
constexpr NamedPicture kPlainPictures[] = {
    {"shading_basecolormap", "common_white"}, {"shading_transmittancemap", "common_white"},
    {"shading_normalmap", "common_nml"},                  {"emissive_map", "common_black"},
    {"emissive_scrolling_map", "common_black"},           {"emissive_emote_map", "common_black"},
    {"emissive_hitfx_flowmap", "common_flw"},             {"emissive_hitfx_shield_map", "common_black"},
    {"emissive_hitfx_stun_map", "common_black"},          {"pattern_map", "common_black"},
};

struct NamedConstant { std::string_view name; f32 value; };

constexpr f32 kNear = -2.f, kFar = 1e6f;   // metres: a fade that ends behind the eye, and one that never starts

constexpr NamedConstant kLayerConstants[] = {
    {"basecolor.tint", 1.f},      {"basecolor.intensity", 1.f},      {"emissive.tint", 1.f},
    {"emissive.intensity", 1.f},               {"rimlighting.intensity", 0.f},    {"opacity.scale", 1.f},
    {"transmittance.tint", 1.f},               {"transmittance.scale", 1.f},
    {"layerblend.blendweightscale", 0.f},      {"layerblend.blendweightoffset", 0.f},   // no layer over the first
    {"layerblend.invertcustomheight", 0.f},    {"layerblend.customheightoffset", 0.f},
    {"layerblend.colorblendfactor", 1.f},      {"layerblend.emissiveblendfactor", 1.f},
};
constexpr NamedConstant kFades[] = {
    {"fade.nearstart", kNear}, {"fade.nearend", kNear + 1.f}, {"fade.farstart", kFar}, {"fade.farend", kFar + 1.f}};
constexpr NamedConstant kTransforms[] = {
    {"uvtransform.uscale", 1.f}, {"uvtransform.vscale", 1.f},      {"uvtransform.uoffset", 0.f},
    {"uvtransform.voffset", 0.f},             {"uvtransform.scrollspeed", 0.f}};
constexpr std::string_view kPictureGroups[] = {"", "basecolor.", "emissive.", "opacity.", "transmittance.", "layerblend.mask"};
constexpr NamedConstant kPlainConstants[] = {
    {"emissive.intensity", 1.f}, {"emissive.tintcolor", 1.f}, {"emissive_tint", 1.f}, {"opacityscale", 1.f}, {"emissivescale", 1.f}};

u64 key(const std::string& name) { return static_cast<u64>(rad_hash(name)); }

PictureKind kind_of(std::string_view name) {
    if (name == "basecolor_map" || name == "albedo_map" || name == "composite_diffuse") return PictureKind::Colour;
    if (name == "emissive_map") return PictureKind::Glow;
    return name == "layerblend_blendmask" || name == "blend_mask" ? PictureKind::Mask : PictureKind::Other;
}

// Read out of the PC shaders of every stock level, by running each on flat pictures. Sorted by set, element and input.
constexpr PictureConstants kPictureConstants[] = {
#include "picture_constants.inc"
};

}  // namespace

std::optional<PictureSlot> picture_slot(u64 input) {
    static const std::unordered_map<u64, PictureSlot> slots = [] {
        std::unordered_map<u64, PictureSlot> out;
        for (const auto& [name, neutral] : kPlainPictures) out[key(std::string(name))] = {key(std::string(neutral)), 0, name == "shading_basecolormap" ? PictureKind::Colour : kind_of(name)};
        for (u32 layer = 0; layer < kLayers; ++layer)
            for (const auto& [name, neutral] : kLayerPictures)
                out[key("layer" + std::to_string(layer) + "_" + std::string(name))] = {key(std::string(neutral)), layer, kind_of(name)};
        return out;
    }();
    const auto at = slots.find(input);
    return at == slots.end() ? std::nullopt : std::optional(at->second);
}

std::optional<f32> neutral_constant(u64 property) {
    static const std::unordered_map<u64, f32> values = [] {
        std::unordered_map<u64, f32> out;
        for (const auto& [name, value] : kPlainConstants) out[key(std::string(name))] = value;
        for (u32 n = 0; n < kLayers; ++n) {
            const std::string layer = "layer" + std::to_string(n) + ".";
            for (const auto& [name, value] : kLayerConstants) out[key(layer + std::string(name))] = value;
            for (const std::string_view group : kPictureGroups) {
                for (const auto& [name, value] : kTransforms) out[key(layer + std::string(group) + std::string(name))] = value;
                if (group.empty()) continue;
                for (const auto& [name, value] : kFades) out[key(layer + std::string(group) + std::string(name))] = value;
            }
        }
        return out;
    }();
    const auto at = values.find(property);
    return at == values.end() ? std::nullopt : std::optional(at->second);
}

const PictureConstants* picture_constants(const codecs::ShadersetRowKey& pc_row, u64 input) {
    const auto by_place = [](const PictureConstants& c) { return std::make_tuple(c.shaderset, c.element, c.input); };
    const auto at = std::ranges::lower_bound(kPictureConstants, std::make_tuple(pc_row.shaderset, u32{pc_row.element}, input), {}, by_place);
    return at != std::end(kPictureConstants) && by_place(*at) == std::make_tuple(pc_row.shaderset, u32{pc_row.element}, input) ? at : nullptr;
}

std::vector<std::pair<u64, std::array<f32, 3>>> slot_properties(u64 quest_input, const PictureConstants& c) {
    const std::optional<PictureSlot> slot = picture_slot(quest_input);
    if (!slot || slot->kind == PictureKind::Other) return {};
    const std::string layer = "layer" + std::to_string(slot->layer) + ".";
    std::vector<std::pair<u64, std::array<f32, 3>>> out;
    const auto set = [&](std::string_view name, std::array<f32, 3> value) { out.emplace_back(key(layer + std::string(name)), value); };
    const auto transform = [&](std::string_view group) {
        set(std::string(group) + "uvtransform.uscale", {c.scale[0]});
        set(std::string(group) + "uvtransform.vscale", {c.scale[1]});
        set(std::string(group) + "uvtransform.scrollspeed", {c.scroll});
    };
    if (slot->kind == PictureKind::Mask) {
        set("layerblend.blendfade", {c.look[0]});
        set("layerblend.customheightscale", {c.look[1]});
        set("layerblend.customheightoffset", {c.look[2]});
        set("layerblend.blendweightscale", {1.f});
        transform("layerblend.mask");
        if (std::ranges::any_of(c.fill, [](f32 v) { return v != 0; })) set("basecolor.tint", c.fill);
        return out;
    }
    const std::string_view group = slot->kind == PictureKind::Glow ? "emissive." : "basecolor.";
    set(std::string(group) + "tint", c.look);
    transform(group);
    return out;
}

BlendLook blend_look(u16 blend_mode) noexcept {
    switch (blend_mode) {
        case 0: case 15: return BlendLook::Opaque;
        case 1: case 6: case 8: return BlendLook::Adds;
        case 12: return BlendLook::AddsAndFilters;
        default: return BlendLook::Covers;
    }
}

namespace {

constexpr u16 kForwardOpaque = 1, kTransparent = 2, kDepthFail = 3, kAlphaTested = 10, kRefraction = 12, kSky = 14, kAfterAntialiasing = 15;
constexpr u16 kOpaque = 0, kAdd = 1, kAlpha = 7, kAlphaAdd = 8, kAlphaKeepsTarget = 10;

// Quest draws no low-resolution, refraction or skirt pass (CGRenderer::MainPassRenderPool and CGRenderPassMainAndroid::Render,
// libr15). A depth fail material shows only where something covers it, so a stand-in is one only when the PC material is.
u16 quest_see_through_type(u16 pc, u16 shader) noexcept {
    if (pc == kDepthFail || pc == kAfterAntialiasing) return pc;
    return pc == kSky && shader == kSky ? kSky : kTransparent;
}

}  // namespace

Surface surface_of(DrawState s) noexcept {
    if (s.material_type == kAlphaTested || s.blend_mode == 15) return Surface::Cutout;
    return blend_look(s.blend_mode) == BlendLook::Opaque ? Surface::Solid : Surface::SeeThrough;
}

DrawState stand_in_state(DrawState pc, DrawState shader, bool coloured) noexcept {
    const Surface from = surface_of(pc), to = surface_of(shader);
    const u16     type = quest_see_through_type(pc.material_type, shader.material_type);
    if (from == Surface::Solid) {
        if (pc.material_type == kRefraction) return {type, kAdd};   // heat haze: a solid plate would hide what it only bends
        if (codecs::material_type_is_transparent(pc.material_type)) return {type, kOpaque};
        return to == Surface::Solid && !codecs::material_type_is_transparent(shader.material_type) ? shader : DrawState{kForwardOpaque, kOpaque};
    }
    if (from == Surface::Cutout) return to == Surface::Cutout ? shader : to == Surface::SeeThrough ? DrawState{kTransparent, kAlpha} : DrawState{kForwardOpaque, kOpaque};

    const BlendLook look = blend_look(pc.blend_mode);
    const bool      covers = look == BlendLook::Covers || (look == BlendLook::AddsAndFilters && coloured);
    if (to == Surface::Cutout) return shader;
    if (to == Surface::Solid) return look == BlendLook::Covers ? DrawState{kForwardOpaque, kOpaque} : DrawState{type, kAdd};
    // A shader that adds writes no alpha to cover with; one that covers leaves its colour unmasked.
    if (blend_look(shader.blend_mode) != BlendLook::Covers && shader.blend_mode != kAlphaAdd) return {type, shader.blend_mode};
    if (covers) return {type, pc.blend_mode == kAlphaKeepsTarget ? kAlphaKeepsTarget : kAlpha};
    return {type, kAlphaAdd};
}

}  // namespace echo::quest

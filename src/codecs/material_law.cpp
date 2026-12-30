// NOTICE: parts of this file are adapted from, or describe, Echo VR's shaders, solely for interoperability (an
// accurate material preview). They are not original EchoConstruct work and this file is excluded from
// EchoConstruct's MIT licence. All rights belong to their respective owners (Echo VR's developer and publisher); no
// ownership is claimed, EchoConstruct is not affiliated with or endorsed by them, and the adapted parts will be
// removed on a rights holder's request. See NOTICE and LICENSE.
#include <echo/codecs/material_law.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "echo/codecs/material_resource.hpp"

namespace echo::codecs {
namespace {

struct PropertyKeys {
    u64 base_tint, base_intensity;
    u64 emissive_enabled, emissive_tint, emissive_intensity, emissive_vertex_colour;
    u64 fade_near, fade_far, near_start, near_end, far_start, far_end;
    u64 emissive_scale, flat_emissive_intensity, flat_emissive_tint, opacity_scale, opacity_threshold;
    u64 basecolor_map, emissive_map;
    u64 transmittance_scale, transmittance_tint, transmittance_fresnel, transmittance_fresnel_factor;
};

u64 key(const char* name) { return static_cast<u64>(rad_hash(name)); }

const PropertyKeys& keys() {
    static const PropertyKeys k{
        key("layer0.basecolor.tint"),
        key("layer0.basecolor.intensity"),
        key("layer0.emissive.enabled"),
        key("layer0.emissive.tint"),
        key("layer0.emissive.intensity"),
        key("layer0.emissive.applyvtxcolor"),
        key("layer0.emissive.fade.enablenear"),
        key("layer0.emissive.fade.enablefar"),
        key("layer0.emissive.fade.nearstart"),
        key("layer0.emissive.fade.nearend"),
        key("layer0.emissive.fade.farstart"),
        key("layer0.emissive.fade.farend"),
        key("emissivescale"),
        key("layer0_emissive_intensity"),
        key("layer0_emissive_tint_color"),
        key("opacityscale"),
        key("opacitythreshold"),
        key("layer0_basecolor_map"),
        key("layer0_emissive_map"),
        key("layer0.transmittance.scale"),
        key("layer0.transmittance.tint"),
        key("layer0.transmittance.enablefresnel"),
        key("layer0.transmittance.fresnelfactor"),
    };
    return k;
}

// A property's stored words, or nothing when the material's layout does not carry the field.
bool read_words(const MaterialResource& m, u64 name, u32* out, u32 count) {
    const MatPropHandle* h = m.find_property(name);
    if (h == nullptr || !h->valid() || h->size != count * 4u || (h->offset % 4u) != 0u) return false;
    const std::size_t first = h->offset / 4u;
    if (first + count > m.properties.size()) return false;
    std::copy_n(m.properties.begin() + static_cast<std::ptrdiff_t>(first), count, out);
    return true;
}

bool read_f32(const MaterialResource& m, u64 name, f32& out) {
    u32 w = 0;
    if (!read_words(m, name, &w, 1)) return false;
    std::memcpy(&out, &w, 4);
    return true;
}

bool read_vec3(const MaterialResource& m, u64 name, Vec3& out) {
    u32 w[3]{};
    if (!read_words(m, name, w, 3)) return false;
    std::memcpy(&out.x, &w[0], 4);
    std::memcpy(&out.y, &w[1], 4);
    std::memcpy(&out.z, &w[2], 4);
    return true;
}

bool read_bool(const MaterialResource& m, u64 name) {
    u32 w = 0;
    return read_words(m, name, &w, 1) && w != 0u;
}

f32 saturate(f32 v) { return std::clamp(v, 0.f, 1.f); }

Vec3 mul(Vec3 a, Vec3 b) { return {a.x * b.x, a.y * b.y, a.z * b.z}; }
Vec3 mul(Vec3 a, f32 s) { return {a.x * s, a.y * s, a.z * s}; }

}  // namespace

MaterialSpecularParams material_specular_params(const MaterialResource& m) {
    static const u64 sqrt_roughness = key("layer0.specular.sqrtroughness");
    static const u64 metallic = key("layer0.specular.metallicoffset");
    static const u64 tint_offset = key("layer0.specular.basecolortintoffset");
    static const u64 diffuse_intensity = key("layer0.specular.diffuseintensity");
    MaterialSpecularParams p;
    p.has_specular = read_f32(m, sqrt_roughness, p.sqrt_roughness);
    if (p.has_specular) {
        read_f32(m, metallic, p.metallic);
        read_f32(m, tint_offset, p.tint_offset);
        read_f32(m, diffuse_intensity, p.diffuse_intensity);
    }
    return p;
}

MaterialRimParams material_rim_params(const MaterialResource& m, u32 layer) {
    const std::string prefix = "layer" + std::to_string(layer) + ".rimlighting.";
    MaterialRimParams p;
    Vec3 tint{};
    f32  intensity = 0.f, emissive_scale = 1.f;
    if (!read_bool(m, key((prefix + "enabled").c_str())) || !read_vec3(m, key((prefix + "tint").c_str()), tint) ||
        !read_f32(m, key((prefix + "intensity").c_str()), intensity) || !read_f32(m, key((prefix + "falloff").c_str()), p.falloff)) {
        return {};
    }
    read_f32(m, keys().emissive_scale, emissive_scale);
    p.radiance = mul(tint, intensity * emissive_scale);
    p.invert = read_bool(m, key((prefix + "invert").c_str()));
    p.enabled = true;
    return p;
}

MaterialLayerBlendParams material_layer_blend_params(const MaterialResource& m, u32 layer) {
    const std::string prefix = "layer" + std::to_string(layer) + ".layerblend.";
    const auto name = [&](const char* leaf) { return key((prefix + leaf).c_str()); };
    MaterialLayerBlendParams p;
    p.present = read_f32(m, name("customheightscale"), p.height_scale) && read_f32(m, name("customheightoffset"), p.height_offset)
                && read_f32(m, name("blendweightscale"), p.weight_scale) && read_f32(m, name("blendweightoffset"), p.weight_offset)
                && read_f32(m, name("blendfade"), p.fade) && read_f32(m, name("emissiveblendfactor"), p.emissive_factor);
    p.invert_height = read_bool(m, name("invertcustomheight"));
    return p;
}

MaterialRimLayerParams material_rim_layer_params(const MaterialResource& m, u32 layer) {
    const std::string l = "layer" + std::to_string(layer) + ".";
    const auto name = [&](const char* leaf) { return key((l + leaf).c_str()); };
    MaterialRimLayerParams p;
    p.rim = material_rim_params(m, layer);
    if (!p.rim.enabled) return p;
    const auto uv_transform = [&](const char* group, MaterialUvTransform& t) {
        const std::string g = std::string("rimlighting.") + group + ".";
        if (!read_bool(m, name((g + "enabled").c_str()))) return;
        read_f32(m, name((g + "uscale").c_str()), t.uscale);
        read_f32(m, name((g + "vscale").c_str()), t.vscale);
        read_f32(m, name((g + "uoffset").c_str()), t.uoffset);
        read_f32(m, name((g + "voffset").c_str()), t.voffset);
    };
    uv_transform("uvtransform", p.uv);
    p.map2 = read_bool(m, name("rimlighting.enablemap2"));
    if (p.map2) uv_transform("uvtransform2", p.uv2);
    if (read_bool(m, name("flowmap.enabled")) && read_bool(m, name("flowmap.enableprogression"))) {
        f32 offset = 0.f;
        read_f32(m, name("flowmap.offset"), offset);
        read_f32(m, name("flowmap.progressionscale"), p.flow_scale);
        p.flow_phase = offset - std::floor(offset);
    }
    p.near_fade = read_bool(m, name("rimlighting.fade.enablenear")) && read_f32(m, name("rimlighting.fade.nearstart"), p.near_start)
                  && read_f32(m, name("rimlighting.fade.nearend"), p.near_end);
    return p;
}

MaterialLayerUv material_layer_uv(const MaterialResource& m, u32 layer) {
    const std::string g = "layer" + std::to_string(layer) + ".uvtransform.";
    const auto name = [&](const char* leaf) { return key((g + leaf).c_str()); };
    MaterialLayerUv t;
    if (!read_bool(m, name("enabled"))) return t;
    read_f32(m, name("uscale"), t.uv.uscale);
    read_f32(m, name("vscale"), t.uv.vscale);
    read_f32(m, name("uoffset"), t.uv.uoffset);
    read_f32(m, name("voffset"), t.uv.voffset);
    read_f32(m, name("scrollspeed"), t.scroll_speed);
    return t;
}

f32 material_normal_intensity(const MaterialResource& m, u32 layer) {
    f32 intensity = 1.f;
    read_f32(m, key(("layer" + std::to_string(layer) + ".normalmap.intensity").c_str()), intensity);
    return intensity;
}

MaterialBlendParams material_blend_params(const MaterialResource& m) {
    const PropertyKeys& k = keys();
    MaterialBlendParams p;
    f32  scale = 0.f;
    Vec3 tint{};
    if (read_f32(m, k.transmittance_scale, scale) && read_vec3(m, k.transmittance_tint, tint)) {
        p.transmittance = mul(tint, scale);
        p.has_transmittance = true;
        p.fresnel = read_bool(m, k.transmittance_fresnel);
        read_f32(m, k.transmittance_fresnel_factor, p.fresnel_factor);
    }
    read_f32(m, k.opacity_scale, p.opacity_scale);
    read_f32(m, k.opacity_threshold, p.alpha_cutoff);
    return p;
}

namespace {

struct LayerKeys {
    u64 layer_enabled, enabled, tint, intensity, blend;
    u64 fade_near, fade_far, near_start, near_end, far_start, far_end;
    u64 weight_scale, weight_offset, weight_fade, vertex_colour, blend_mode, blend_operation;
};

const std::array<LayerKeys, 3>& upper_layer_keys() {
    static const std::array<LayerKeys, 3> upper = [] {
        std::array<LayerKeys, 3> out{};
        for (int i = 0; i < 3; ++i) {
            const std::string layer = "layer" + std::to_string(i + 1);
            const auto k = [&](const char* field) { return key((layer + field).c_str()); };
            out[i] = {k(".enabled"), k(".emissive.enabled"), k(".emissive.tint"), k(".emissive.intensity"),
                      k(".layerblend.emissiveblendfactor"), k(".emissive.fade.enablenear"), k(".emissive.fade.enablefar"),
                      k(".emissive.fade.nearstart"), k(".emissive.fade.nearend"), k(".emissive.fade.farstart"),
                      k(".emissive.fade.farend"), k(".layerblend.blendweightscale"), k(".layerblend.blendweightoffset"),
                      k(".layerblend.blendfade"), k(".emissive.applyvtxcolor"), k(".layerblend.blendmode"),
                      k(".layerblend.blendoperation")};
        }
        return out;
    }();
    return upper;
}

// Layers 1-3 as the unlit layered PS reads them (a9d6a6c0...ll): per layer tint x intensity x map x
// near x far fade (:1341-1374, the same window arithmetic as layer 0 at :1313-1336), times
// w = saturate(saturate(blendweightscale x BLEND + blendweightoffset) / max(blendfade, 0.001)) x
// emissiveblendfactor (:1356-1362, BLEND = the VS's COLOR1.xyz); the sum over all four layers is
// multiplied by emissivescale (:1475-1477). The fade enables choose the permutation, as for layer 0.
MaterialLayerLaws read_upper_layers(const MaterialResource& m) {
    MaterialLayerLaws out{};
    const std::array<LayerKeys, 3>& keys3 = upper_layer_keys();
    for (std::size_t i = 0; i < keys3.size(); ++i) {
        const LayerKeys& k = keys3[i];
        MaterialLayerLaw& l = out[i];
        Vec3 tint{};
        f32  intensity = 0.f;
        if (m.find_property(k.layer_enabled) != nullptr && !read_bool(m, k.layer_enabled)) continue;
        if (!read_bool(m, k.enabled) || !read_vec3(m, k.tint, tint) || !read_f32(m, k.intensity, intensity)) continue;
        l.emission = mul(tint, intensity);
        l.flags = kLayerEmissive;
        read_f32(m, k.blend, l.blend_factor);
        read_f32(m, k.weight_scale, l.weight_scale);
        read_f32(m, k.weight_offset, l.weight_offset);
        read_f32(m, k.weight_fade, l.weight_fade);
        if (read_bool(m, k.fade_near) && read_f32(m, k.near_start, l.near_start) && read_f32(m, k.near_end, l.near_end)) {
            l.flags |= kLayerFadeNear;
        }
        if (read_bool(m, k.fade_far) && read_f32(m, k.far_start, l.far_start) && read_f32(m, k.far_end, l.far_end)) {
            l.flags |= kLayerFadeFar;
        }
    }
    return out;
}

// How the lit PS blends an enabled upper layer, glowing or not. blendoperation 1 adds the layer, 0 also takes
// its weight from the layers below. The weight is the unlit one with a height term: blendmode 2 multiplies the
// layer's mask in before the last saturate, 1 subtracts the mask before the division by blendfade, 0 subtracts
// layer 0's height there when the layout has one.
MaterialLayerLaws read_lit_layers(const MaterialResource& m) {
    static const u64 base_height = key("layer0.height_occlusion.heightscale");
    MaterialLayerLaws out = read_upper_layers(m);
    for (std::size_t i = 0; i < out.size(); ++i) {
        const LayerKeys& k = upper_layer_keys()[i];
        MaterialLayerLaw& l = out[i];
        u32 mode = 0, operation = 0;
        if (m.find_property(k.layer_enabled) != nullptr && !read_bool(m, k.layer_enabled)) continue;
        if (!read_words(m, k.blend_mode, &mode, 1) || !read_words(m, k.blend_operation, &operation, 1)) continue;
        read_f32(m, k.blend, l.blend_factor);
        read_f32(m, k.weight_scale, l.weight_scale);
        read_f32(m, k.weight_offset, l.weight_offset);
        read_f32(m, k.weight_fade, l.weight_fade);
        if (read_bool(m, k.vertex_colour)) l.flags |= kLayerVertexColour;
        if (operation == 0u) l.flags |= kLayerCovers;
        if (mode == 2u) l.flags |= kLayerTimesMask;
        if (mode == 1u) l.flags |= kLayerLessHeight;
        if (mode == 0u && m.find_property(base_height) != nullptr) l.flags |= kLayerLessHeight | kLayerBaseHeight;
    }
    return out;
}

// What the bake emits for a layered element: every emitting layer's tint x intensity x
// emissiveblendfactor summed onto layer 0's (GI_PARITY round 2 F2), with no view term.
Vec3 layer_sum(Vec3 layer0, const MaterialLayerLaws& upper) {
    Vec3 sum = layer0;
    for (const MaterialLayerLaw& l : upper) {
        if ((l.flags & kLayerEmissive) == 0u) continue;
        sum = {sum.x + l.emission.x * l.blend_factor, sum.y + l.emission.y * l.blend_factor,
               sum.z + l.emission.z * l.blend_factor};
    }
    return sum;
}

bool any_layer_emits(const MaterialLayerLaws& upper) {
    return std::any_of(upper.begin(), upper.end(), [](const MaterialLayerLaw& l) { return (l.flags & kLayerEmissive) != 0u; });
}

}  // namespace

MaterialLawParams material_law_params(const MaterialResource& m) {
    const PropertyKeys& k = keys();
    MaterialLawParams p;
    if (read_vec3(m, k.base_tint, p.base_tint) && read_f32(m, k.base_intensity, p.base_intensity)) {
        p.flags |= kLawHasBaseColour;
    }
    read_f32(m, k.emissive_scale, p.emissive_scale);
    read_f32(m, k.opacity_scale, p.opacity_scale);
    if (read_bool(m, k.emissive_enabled) && read_vec3(m, k.emissive_tint, p.emissive_tint)
        && read_f32(m, k.emissive_intensity, p.emissive_intensity)) {
        p.flags |= kLawHasEmissive;
        if (read_bool(m, k.emissive_vertex_colour)) p.flags |= kLawVertexColour;
        if (any_layer_emits(read_upper_layers(m))) p.flags |= kLawLayered;
        // The unlit variant (ps_08) and the layered ones evaluate the fade; the other lit ones never load it.
        if ((p.flags & kLawHasBaseColour) == 0u || (p.flags & kLawLayered) != 0u) {
            if (read_bool(m, k.fade_near) && read_f32(m, k.near_start, p.near_start)
                && read_f32(m, k.near_end, p.near_end)) {
                p.flags |= kLawFadeNear;
            }
            if (read_bool(m, k.fade_far) && read_f32(m, k.far_start, p.far_start)
                && read_f32(m, k.far_end, p.far_end)) {
                p.flags |= kLawFadeFar;
            }
        }
    } else if (u32 tint[4]{}; read_f32(m, k.flat_emissive_intensity, p.emissive_intensity)
                                && read_words(m, k.flat_emissive_tint, tint, 4)) {
        // The per-material shadersets (dyson's lightstrips): matparamcb carries only these two (the
        // tint a float4), the PS raises the tint to 2.2 itself and always multiplies the vertex colour in.
        f32 rgb[3];
        std::memcpy(rgb, tint, sizeof rgb);
        p.emissive_tint = {std::pow(saturate(rgb[0]), 2.2f), std::pow(saturate(rgb[1]), 2.2f), std::pow(saturate(rgb[2]), 2.2f)};
        p.flags |= kLawHasEmissive | kLawVertexColour;
        if (any_layer_emits(read_upper_layers(m))) p.flags |= kLawLayered;
    }
    return p;
}

MaterialLayerLaws material_layer_laws(const MaterialResource& m) {
    const u32 flags = material_law_params(m).flags;
    if ((flags & kLawLayered) == 0u) return {};
    return (flags & kLawHasBaseColour) != 0u ? read_lit_layers(m) : read_upper_layers(m);
}

bool material_base_height(const MaterialResource& m, MaterialLayerBlendParams& out) {
    static const u64 scale = key("layer0.height_occlusion.heightscale");
    static const u64 offset = key("layer0.height_occlusion.heightoffset");
    static const u64 invert = key("layer0.height_occlusion.invertheight");
    f32 s = 1.f, o = 0.f;
    if (!read_f32(m, scale, s) || !read_f32(m, offset, o)) return false;
    out.height_scale = s;
    out.height_offset = o;
    out.invert_height = read_bool(m, invert);
    return true;
}

Vec3 law_albedo(const MaterialLawParams& p, Vec3 base_texel) {
    if ((p.flags & kLawHasBaseColour) == 0u) return base_texel;
    return mul(mul(p.base_tint, p.base_intensity), base_texel);
}

// ps_08:666-678, with its max() guards against a zero-width ramp.
f32 law_fade(const MaterialLawParams& p, f32 eye_distance) {
    f32 fade = 1.f;
    if ((p.flags & kLawFadeNear) != 0u) {
        const f32 width = std::max(p.near_end, p.near_start + 0.01f) - p.near_start;
        fade *= saturate((eye_distance - p.near_start) / width);
    }
    if ((p.flags & kLawFadeFar) != 0u) {
        const f32 width = std::max(p.far_end, p.far_start + 0.01f) - p.far_start;
        fade *= 1.f - saturate((eye_distance - p.far_start) / width);
    }
    return fade;
}

Vec3 law_vertex_colour(u32 colour0_rgba8, const f32 (&instance_colour)[4]) {
    const auto gamma = [](f32 c) { return std::pow(saturate(c), 2.2f); };
    const auto channel = [&](int k) {
        const f32 vertex = static_cast<f32>((colour0_rgba8 >> (8 * k)) & 0xFFu) / 255.f;
        const f32 inst = instance_colour[3] < 0.f ? instance_colour[k] : gamma(instance_colour[k]);
        return gamma(vertex) * inst;
    };
    return {channel(0), channel(1), channel(2)};
}

Vec3 law_emissive(const MaterialLawParams& p, Vec3 emissive_texel, Vec3 vertex_colour,
                  f32 eye_distance) {
    if ((p.flags & kLawHasEmissive) == 0u) return {};
    Vec3 e = mul(mul(mul(p.emissive_tint, p.emissive_intensity * p.emissive_scale), emissive_texel),
                 law_fade(p, eye_distance));
    if ((p.flags & kLawVertexColour) != 0u) e = mul(e, vertex_colour);
    return e;
}

f32 law_layer_weight(const MaterialLayerLaw& l, f32 blend, f32 height) {
    f32 w = saturate(l.weight_scale * blend + l.weight_offset);
    if ((l.flags & kLayerLessHeight) != 0u) w -= height;
    w /= std::max(l.weight_fade, 0.001f);
    if ((l.flags & kLayerTimesMask) != 0u) w *= height;
    return saturate(w) * l.blend_factor;
}

Vec3 law_layer_emissive(const MaterialLawParams& p, const MaterialLayerLaw& l, Vec3 emissive_texel, Vec3 vertex_colour,
                        f32 weight, f32 eye_distance) {
    if ((p.flags & (kLawHasEmissive | kLawLayered)) != (kLawHasEmissive | kLawLayered)) return {};
    if ((l.flags & kLayerEmissive) == 0u) return {};
    f32 fade = 1.f;
    if ((l.flags & kLayerFadeNear) != 0u) {
        const f32 width = std::max(l.near_end, l.near_start + 0.01f) - l.near_start;
        fade *= saturate((eye_distance - l.near_start) / width);
    }
    if ((l.flags & kLayerFadeFar) != 0u) {
        const f32 width = std::max(l.far_end, l.far_start + 0.01f) - l.far_start;
        fade *= 1.f - saturate((eye_distance - l.far_start) / width);
    }
    const Vec3 e = mul(mul(l.emission, fade * weight * p.emissive_scale), emissive_texel);
    return (l.flags & kLayerVertexColour) != 0u ? mul(e, vertex_colour) : e;
}

f32 law_unlit_alpha(const MaterialLawParams& p, f32 emissive_texel_alpha) {
    return p.opacity_scale * emissive_texel_alpha;
}

// What a bake emits: the PS's emissive sum, every upper layer in full, before its view terms. The camera-distance
// fades and the LOD fade key on a camera the bake does not have, so they are left out (at eye distance 0 a near
// fade zeroed the panels).
static Vec3 bake_emission(const MaterialLawParams& p, const MaterialLayerLaws& upper) {
    if ((p.flags & kLawHasEmissive) == 0u) return {};
    if ((p.flags & kLawLayered) != 0u) return mul(layer_sum(mul(p.emissive_tint, p.emissive_intensity), upper), p.emissive_scale);
    return mul(mul(p.emissive_tint, p.emissive_intensity), p.emissive_scale);
}

Vec3 material_emission(const MaterialResource& m) { return bake_emission(material_law_params(m), read_upper_layers(m)); }

// The terms bake_emission sums, read apart: the same reads in the same order, so they sum to the total.
MaterialEmissionTerms material_emission_terms(const MaterialResource& m) {
    const MaterialLawParams p = material_law_params(m);
    const MaterialLayerLaws upper = read_upper_layers(m);
    MaterialEmissionTerms out;
    out.total = bake_emission(p, upper);
    if ((p.flags & kLawHasEmissive) == 0u) return out;
    const PropertyKeys& k = keys();
    const f32 scale = p.emissive_scale;
    Vec3 tint{};
    f32  intensity = 0.f;
    if (read_bool(m, k.emissive_enabled) && read_vec3(m, k.emissive_tint, tint) && read_f32(m, k.emissive_intensity, intensity)) {
        out.terms.push_back({k.emissive_tint, mul(tint, intensity * scale), mul(tint, scale)});
    } else if (u32 words[4]{}; read_f32(m, k.flat_emissive_intensity, intensity) && read_words(m, k.flat_emissive_tint, words, 4)) {
        f32 rgb[3];
        std::memcpy(rgb, words, sizeof rgb);
        tint = {std::pow(saturate(rgb[0]), 2.2f), std::pow(saturate(rgb[1]), 2.2f), std::pow(saturate(rgb[2]), 2.2f)};
        out.terms.push_back({k.flat_emissive_tint, mul(tint, intensity * scale), mul(tint, scale)});
    }
    if (!any_layer_emits(upper)) return out;
    const std::array<LayerKeys, 3>& keys3 = upper_layer_keys();
    for (std::size_t i = 0; i < upper.size(); ++i) {
        const MaterialLayerLaw& l = upper[i];
        if ((l.flags & kLayerEmissive) == 0u) continue;
        Vec3 layer_tint{};
        read_vec3(m, keys3[i].tint, layer_tint);
        out.terms.push_back({keys3[i].tint, mul(l.emission, l.blend_factor * scale), mul(layer_tint, l.blend_factor * scale)});
    }
    return out;
}

Result<MaterialLaw> material_law(std::span<const u8> bytes) {
    MaterialReader reader;
    std::string    error;
    if (bytes.empty() || !reader.decode(std::vector<u8>(bytes.begin(), bytes.end()), error)) {
        return Result<MaterialLaw>({{Severity::Blocking, "MAT.LAW.DECODE",
                                     "The material resource does not decode: " + error,
                                     "material_law", {}}});
    }
    const MaterialResource&  m = reader.resource();
    const MaterialLawParams  p = material_law_params(m);
    const PropertyKeys&      k = keys();
    MaterialLaw              law;
    law.albedo_factor = law_albedo(p, {1, 1, 1});
    law.emissive_factor = bake_emission(p, read_upper_layers(m));
    if (const u64* t = m.find_texture(k.basecolor_map)) law.albedo_tex = *t;
    if (const u64* t = m.find_texture(k.emissive_map)) law.emissive_tex = *t;
    // Layer 0 is what the total holds beyond the upper layers.
    if (const MaterialLayerLaws upper = read_upper_layers(m); (p.flags & kLawHasEmissive) != 0u && any_layer_emits(upper)) {
        Vec3 layer0 = law.emissive_factor;
        for (std::size_t i = 0; i < upper.size(); ++i) {
            if ((upper[i].flags & kLayerEmissive) == 0u) continue;
            const Vec3 e = mul(upper[i].emission, upper[i].blend_factor * p.emissive_scale);
            layer0 = {layer0.x - e.x, layer0.y - e.y, layer0.z - e.z};
            const u64* t = m.find_texture(key(("layer" + std::to_string(i + 1) + "_emissive_map").c_str()));
            law.emissive_layers[i + 1] = {e, t != nullptr ? *t : 0};
        }
        law.emissive_layers[0] = {layer0, law.emissive_tex};
    }
    law.blend_mode = m.blend_mode;
    law.material_type = m.material_type;
    read_f32(m, k.opacity_threshold, law.alpha_cutoff);
    law.two_sided = (m.flags & 1u) != 0u;
    law.casts_shadow = (m.flags & 2u) != 0u;
    law.look_scales_emissive = false;   // no emissive-bearing variant reads a look or exposure term
    law.emissive_vertex_colour = (p.flags & (kLawHasEmissive | kLawVertexColour)) == (kLawHasEmissive | kLawVertexColour);
    return law;
}

}  // namespace echo::codecs

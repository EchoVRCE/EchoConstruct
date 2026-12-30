// NOTICE: parts of this file are adapted from, or describe, Echo VR's shaders, solely for interoperability (an
// accurate material preview). They are not original EchoConstruct work and this file is excluded from
// EchoConstruct's MIT licence. All rights belong to their respective owners (Echo VR's developer and publisher); no
// ownership is claimed, EchoConstruct is not affiliated with or endorsed by them, and the adapted parts will be
// removed on a rights holder's request. See NOTICE and LICENSE.
#pragma once

// How a material resource's bytes become the albedo, emissive and alpha terms the bake and the
// preview shade with (BAKE design 4.6). Transcribed from the retail pixel shaders; the HLSL mirror
// is src/renderer/shaders/material_law.hlsli and the two must stay term-for-term identical.
//
// The property blob IS the shaderset's matparamcb image and every handle is keyed by the field's
// dotted cbuffer path (`layer0.emissive.tint` @52 in the unlit layout, @164 in the lit one), so the
// law reads by name and never by a per-variant offset.
//
//   albedo   = basecolor.tint * basecolor.intensity * basecolor_map.rgb           (ps_09:1269)
//   emissive = emissive.tint * emissive.intensity * emissivescale * emissive_map.rgb
//              [* COLOR.rgb]  when the variant compiles applyvtxcolor in           (ps_20:952-966)
// A material without the dotted emissive keys but with `layer0_emissive_intensity` and
// `layer0_emissive_tint_color` (a per-material shaderset, e.g. dyson's team lightstrips) emits
//   intensity * saturate(tint)^2.2 * emissive_map.rgb * COLOR.rgb, always      (BK-EMIS: AF3AB762 ps 831-874)
//              [* nearF * farF] in the unlit variant when its fade switches are on (ps_08:666-693)
//   unlit alpha = opacityscale * emissive_map.a                                    (ps_08:693-695)
//
// `enabled`, `applyvtxcolor` and the fade enables are never read by a shader: they choose the
// compiled permutation, which is how they are used here. No shader applies a look scale, exposure
// or clamp to emissive -- it is unbounded linear HDR added to the lit terms.

#include <array>
#include <span>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::codecs {

struct MaterialResource;

struct MaterialLaw {
    Vec3 albedo_factor{1, 1, 1};
    Vec3 emissive_factor{};
    u64  albedo_tex{}, emissive_tex{}, alpha_tex{};
    u16  blend_mode{};      // raw EBlendMode (+24); bakes::alpha_class classifies it
    u16  material_type{};   // raw EMaterialType
    f32  alpha_cutoff{0.5f};
    bool two_sided{};
    bool casts_shadow{true};   // flags bit1: the engine draws it into shadow maps
    bool look_scales_emissive{};
    bool emissive_vertex_colour{};   // emissive_factor is further multiplied by the vertex COLOR term
    // A layered element's emissive_factor split by layer, each with the map that layer samples
    // (0 = unbound, so the layer reads emissive_tex). All zero when the element is not layered.
    struct EmissiveLayer { Vec3 emission{}; u64 tex{}; };
    std::array<EmissiveLayer, 4> emissive_layers{};
};

Result<MaterialLaw> material_law(std::span<const u8> material_resource_bytes);

enum MaterialLawFlags : u32 {
    kLawHasBaseColour = 1u << 0,   // the layout carries layer0.basecolor: a lit variant
    kLawHasEmissive = 1u << 1,     // layer0.emissive.enabled == 1
    kLawVertexColour = 1u << 2,    // layer0.emissive.applyvtxcolor == 1
    kLawFadeNear = 1u << 3,        // unlit or layered variant with layer0.emissive.fade.enablenear
    kLawFadeFar = 1u << 4,         // unlit or layered variant with layer0.emissive.fade.enablefar
    kLawLayered = 1u << 5,         // layers 1-3 emit: see MaterialLayerLaw
};

enum MaterialLayerFlags : u32 {
    kLayerEmissive = 1u << 0,      // layerN.enabled and layerN.emissive.enabled
    kLayerFadeNear = 1u << 1,      // layerN.emissive.fade.enablenear
    kLayerFadeFar = 1u << 2,       // layerN.emissive.fade.enablefar
    // Lit variants only; the unlit one adds its layers by BLEND alone.
    kLayerVertexColour = 1u << 3,  // layerN.emissive.applyvtxcolor
    kLayerCovers = 1u << 4,        // layerblend.blendoperation 0: the layers below keep 1 - weight
    kLayerTimesMask = 1u << 5,     // layerblend.blendmode 2: the weight times the layer's mask
    kLayerLessHeight = 1u << 6,    // blendmode 1 less the layer's mask, blendmode 0 less layer 0's height
    kLayerBaseHeight = 1u << 7,    // the height is layer 0's (blendmode 0), not the layer's mask
};

// The raw constants the law reads, as stored (the floats are linear; see MatPropHandle).
// 16 floats-or-words, the layout material_law.hlsli receives.
struct MaterialLawParams {
    Vec3 base_tint{1, 1, 1};
    f32  base_intensity{1.f};
    Vec3 emissive_tint{};
    f32  emissive_intensity{};
    f32  emissive_scale{1.f};
    f32  opacity_scale{1.f};
    f32  near_start{}, near_end{}, far_start{}, far_end{};
    u32  flags{};
    u32  layer_row{};   // the renderer's row of this batch's MaterialLayerLaw triple; the law never reads it
};
static_assert(sizeof(MaterialLawParams) == 64);

// One of layers 1-3 of a layered element (unlit: shaderset 0x15452003B5EDFAB6 element 5, PS
// a9d6a6c0...ll, lines cited in material_law.cpp; lit: 0x8DCA649A0F11FF8B/0, 0xDF202D54280EE96B/1,
// 0xF972AAC0A880AD59/0, 0xA9B30FE56E616502/43, 0x30B844C03E0A2066/2): each layer has its own emissive term
// and camera-distance fade window, weighted by the vertex BLEND channel of its index (COLOR1.xyz).
struct MaterialLayerLaw {
    Vec3 emission{};          // layerN.emissive.tint x intensity
    u32  flags{};             // MaterialLayerFlags
    f32  near_start{}, near_end{}, far_start{}, far_end{};
    f32  weight_scale{1.f};   // layerN.layerblend.blendweightscale
    f32  weight_offset{};     // layerN.layerblend.blendweightoffset
    f32  weight_fade{1.f};    // layerN.layerblend.blendfade
    f32  blend_factor{1.f};   // layerN.layerblend.emissiveblendfactor
};
static_assert(sizeof(MaterialLayerLaw) == 48);
using MaterialLayerLaws = std::array<MaterialLayerLaw, 3>;

MaterialLawParams material_law_params(const MaterialResource&);
// Layers 1-3 of an element whose params carry kLawLayered; all zero (no kLayerEmissive) otherwise.
MaterialLayerLaws material_layer_laws(const MaterialResource&);
// What the material emits as authored, before its emissive map and any view term: MaterialLaw::emissive_factor
// (tint x intensity x emissivescale, emitting layers folded in). Zero when the variant compiles no emissive term.
Vec3 material_emission(const MaterialResource&);

// One emissive tint parameter's share of material_emission: its tint x intensity (x the layer's emissiveblendfactor)
// x emissivescale, and the same with the intensity taken as 1, which says what a dark material's tint would show.
struct EmissionTerm {
    u64  tint_parameter{};
    Vec3 term{};
    Vec3 at_unit_intensity{};
};
struct MaterialEmissionTerms {
    Vec3                      total{};   // material_emission
    std::vector<EmissionTerm> terms;     // layer 0's tint first, then each emitting upper layer's
};
MaterialEmissionTerms material_emission_terms(const MaterialResource&);

// What a blended or alpha-tested draw reads beside the law. Dual-source glass (blend 12) writes
// saturate(scale * tint * map) to its second target, less pow(1 - N.V, 4 * fresnelfactor + 1) of it
// when enablefresnel is set [shaderset 0x15452003B5EDFAB6 e22, matparamcb @356 @368 @380 @384].
struct MaterialBlendParams {
    Vec3 transmittance{};          // scale x tint; zero when the layout has no transmittance layer
    f32  fresnel_factor{};
    bool fresnel{};
    bool has_transmittance{};
    f32  opacity_scale{1.f};
    f32  alpha_cutoff{0.5f};
};
MaterialBlendParams material_blend_params(const MaterialResource&);

// layerN.rimlighting, an emissive term the lit PS adds before fog [ps 52b2efc7.ll:1286-1308, 1384-1386,
// 4886]: emissivescale x tint x intensity x map.rgb x pow(x, falloff), x = saturate(1 - dot(V, N)),
// and 1 - x when `invert` is set. `radiance` carries tint x intensity x emissivescale.
struct MaterialRimParams {
    Vec3 radiance{};
    f32  falloff{1.f};
    bool enabled{};
    bool invert{};
};
MaterialRimParams material_rim_params(const MaterialResource&, u32 layer);

// layer1's share of the emissive sum, the rim included [ps 52b2efc7.ll:1321-1361]: h = saturate(height_scale x
// layer1_layerblend_blendmask.r + height_offset), 1 - h when inverted; w = saturate(saturate(weight_scale x
// BLEND.x + weight_offset) / max(fade, .001) x h) x emissive_factor. BLEND is the mesh's COLOR1 (vs 48bd0580
// stores COLOR1.xyz to BLEND unchanged).
struct MaterialLayerBlendParams {
    f32  height_scale{1.f};
    f32  height_offset{};
    f32  weight_scale{1.f};
    f32  weight_offset{};
    f32  fade{1.f};
    f32  emissive_factor{};
    bool invert_height{};
    bool present{};   // every field above read from the material
};
MaterialLayerBlendParams material_layer_blend_params(const MaterialResource&, u32 layer);
// Puts layer0.height_occlusion's scale, offset and invert into the height fields; false when the layout has none.
bool material_base_height(const MaterialResource&, MaterialLayerBlendParams& out);

// A rim layer as the rim-only PS draws it (a material with no base colour, e.g. the goal's dome)
// [ps d20ff0db.ll:1049-1284]: the map, and map2 when enablemap2, each sampled through its uvtransform at
// the UV the flowmap displaces, x the near fade saturate((d - nearstart) / (max(nearend, nearstart + .01)
// - nearstart)) when fade.enablenear. The flow displacement is (2 flowmap.rg - 1) x p x progressionscale
// and (... x frac(p + .5) ...), lerped by |.5 - p| x 2, p = frac(time x progressionspeed + offset); the
// preview has no clock, so time is 0 and the uvtransforms do not scroll.
struct MaterialUvTransform {
    f32 uscale{1.f}, vscale{1.f}, uoffset{}, voffset{};
};
struct MaterialRimLayerParams {
    MaterialRimParams   rim{};
    MaterialUvTransform uv{}, uv2{};
    f32  flow_phase{};   // p at time 0
    f32  flow_scale{};   // 0: the flowmap does not displace
    f32  near_start{}, near_end{};
    bool map2{};
    bool near_fade{};
};
MaterialRimLayerParams material_rim_layer_params(const MaterialResource&, u32 layer);
// layerN.uvtransform, which layer N's maps sample through: uv * (uscale, vscale) + (uoffset, voffset), plus
// scrollspeed x time along v. Identity while the material leaves it off.
struct MaterialLayerUv {
    MaterialUvTransform uv{};
    f32 scroll_speed{};
};
MaterialLayerUv material_layer_uv(const MaterialResource&, u32 layer);

// layerN.normalmap.intensity, the lerp from the vertex normal to the map's [ps 52b2efc7.ll:1253-1285]; 1 when unset.
f32 material_normal_intensity(const MaterialResource&, u32 layer);

// The specular layer's scalars, each offsetting or scaling one channel of layer0_specular_map
// [ps 52b2efc7.ll:1240-1252]: metallic = saturate(r + metallicoffset), sqrt roughness = sqrtroughness x g,
// base-colour tint = saturate(b + basecolortintoffset), diffuse = saturate(diffuseintensity x a).
struct MaterialSpecularParams {
    f32  sqrt_roughness{1.f};
    f32  metallic{};
    f32  tint_offset{};
    f32  diffuse_intensity{1.f};
    bool has_specular{};   // the layout carries layer0.specular.sqrtroughness
};

MaterialSpecularParams material_specular_params(const MaterialResource&);

Vec3 law_albedo(const MaterialLawParams&, Vec3 base_texel);
f32  law_fade(const MaterialLawParams&, f32 eye_distance);
// The vertex shader's COLOR output from the mesh's COLOR0 (RGBA8, red in the low byte) and the
// placement's instance colour r,g,b,a                                        (vs.ll %395-%432)
Vec3 law_vertex_colour(u32 colour0_rgba8, const f32 (&instance_colour)[4]);
Vec3 law_emissive(const MaterialLawParams&, Vec3 emissive_texel, Vec3 vertex_colour, f32 eye_distance);
// An upper layer's share. `blend` is the BLEND channel of the layer's index (x for layer 1), `height` its scaled
// mask or layer 0's scaled height, read only under kLayerTimesMask and kLayerLessHeight.
f32  law_layer_weight(const MaterialLayerLaw&, f32 blend, f32 height);
// One upper layer's emission at that weight.
Vec3 law_layer_emissive(const MaterialLawParams&, const MaterialLayerLaw&, Vec3 emissive_texel, Vec3 vertex_colour,
                        f32 weight, f32 eye_distance);
f32  law_unlit_alpha(const MaterialLawParams&, f32 emissive_texel_alpha);

}  // namespace echo::codecs

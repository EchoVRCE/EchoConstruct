// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=ecbfd63c262e fn=sp_ecbfd63c262e
// @slots 18,19,20,28,29
// @param 12 0 layer0.basecolor.tint
// @param 13 1 layer0.basecolor.tint
// @param 14 2 layer0.basecolor.tint
// @param 15 0 layer0.basecolor.intensity
// @param 32 0 layer0.specular.metallicoffset
// @param 33 0 layer0.specular.sqrtroughness
// @param 34 0 layer0.specular.basecolortintoffset
// @param 35 0 layer0.specular.diffuseintensity
// @param 41 0 layer0.emissive.tint
// @param 42 1 layer0.emissive.tint
// @param 43 2 layer0.emissive.tint
// @param 44 0 layer0.emissive.intensity
// @param 205 0 layer1.layerblend.blendfade
// @param 221 0 layer1.layerblend.blendweightscale
// @param 222 0 layer1.layerblend.blendweightoffset
// @param 224 0 layer1.layerblend.colorblendfactor
// @param 225 0 layer1.layerblend.specularblendfactor
// @param 228 0 layer1.layerblend.emissiveblendfactor
// @param 244 0 layer2.basecolor.tint
// @param 245 1 layer2.basecolor.tint
// @param 246 2 layer2.basecolor.tint
// @param 247 0 layer2.basecolor.intensity
// @param 264 0 layer2.specular.metallicoffset
// @param 265 0 layer2.specular.sqrtroughness
// @param 266 0 layer2.specular.basecolortintoffset
// @param 267 0 layer2.specular.diffuseintensity
// @param 321 0 layer2.layerblend.blendfade
// @param 337 0 layer2.layerblend.blendweightscale
// @param 338 0 layer2.layerblend.blendweightoffset
// @param 340 0 layer2.layerblend.colorblendfactor
// @param 341 0 layer2.layerblend.specularblendfactor
// @param 344 0 layer2.layerblend.emissiveblendfactor
// @param 364 0 emissivescale
// @oracle set=15452003B5EDFAB6 element=11 model=static live=1
// 51ab52c9a76f's three-layer disc with SEmissiveParams in place of each layer's normal map
// (ps_15452003B5EDFAB6_e011_ecbfd63c262e.ll :1281-1379). Only layer 0's basecolor, specular and emissive and layer 2's
// basecolor and specular are sampled; layer 1 has no maps. n is the vertex normal and cavity = specular occlusion = 1.
// A layer's weight has no height term: w = sat(sat(blendweightscale x blend + blendweightoffset) / max(blendfade, 0.001)).
#include "body_disc_sh_lightmap.hlsli"

float spfd_weight(MaterialPass p, uint at, float blend) {
    const float c = saturate(bp_matparam(p, at + 68u) * blend + bp_matparam(p, at + 72u));
    return saturate(c / max(bp_matparam(p, at + 4u), 0.00100000005f));
}

float4 sp_ecbfd63c262e(VSOut i, MaterialPass p) {
    const float slice = float(i.arraytexidx);
    const float valid = uint(slice) != 0xFFFFFFFFu ? 1.0f : 0.0f;
    SpbDslSurface s = spb_dsl_layer(p, valid, bp_tex_array(p, 0u, i.uv, slice).rgb, bp_tex_array(p, 1u, i.uv, slice) * valid,
                                    48u, 128u, 1.0f);
    const float3 emissive_tint = float3(bp_matparam(p, 164u), bp_matparam(p, 168u), bp_matparam(p, 172u));
    float3 emissive = emissive_tint * valid * bp_matparam(p, 176u) * bp_matparam(p, 1456u) *
                      bp_tex_array(p, 2u, i.uv, slice).rgb;

    // Layer 1 blends toward albedo 0, metal 0, roughness 0.1, tint mix 1, diffuse scale 0 and no emissive (:1309-1327).
    const float w1 = spfd_weight(p, 816u, i.blend.x);
    const float tc1 = w1 * bp_matparam(p, 896u);
    const float ts1 = w1 * bp_matparam(p, 900u);
    s.albedo *= 1.0f - tc1;
    s.rough = (1.0f - ts1) * s.rough + ts1 * 0.100000001f;
    s.metal *= 1.0f - ts1;
    s.diffuse_scale *= 1.0f - ts1;
    s.tint_mix = (1.0f - ts1) * s.tint_mix + ts1;
    emissive *= 1.0f - w1 * bp_matparam(p, 912u);

    const SpbDslSurface s2 = spb_dsl_layer(p, valid, bp_tex_array(p, 3u, i.uv, slice).rgb,
                                           bp_tex_array(p, 4u, i.uv, slice) * valid, 976u, 1056u, 1.0f);
    const float w2 = spfd_weight(p, 1280u, i.blend.y);
    const float tc2 = w2 * bp_matparam(p, 1360u);
    const float ts2 = w2 * bp_matparam(p, 1364u);
    s.albedo = s.albedo * (1.0f - tc2) + s2.albedo * tc2;
    s.rough = (1.0f - ts2) * s.rough + ts2 * s2.rough;
    s.metal = (1.0f - ts2) * s.metal + ts2 * s2.metal;
    s.diffuse_scale = (1.0f - ts2) * s.diffuse_scale + ts2 * s2.diffuse_scale;
    s.tint_mix = (1.0f - ts2) * s.tint_mix + ts2 * s2.tint_mix;
    emissive *= 1.0f - w2 * bp_matparam(p, 1376u);

    return float4(spb_dsl_lit(i, p, s, normalize(i.normal), emissive, RT_LIGHTS_STATIC, float2(1.0f, 1.0f)), 1.0f);
}

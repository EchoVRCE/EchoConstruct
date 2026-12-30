// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=51ab52c9a76f fn=sp_51ab52c9a76f
// @slots 18,19,20,22,24,25,26,28,29,30,31,32,34,35
// @param 12 0 layer0.basecolor.tint
// @param 13 1 layer0.basecolor.tint
// @param 14 2 layer0.basecolor.tint
// @param 15 0 layer0.basecolor.intensity
// @param 32 0 layer0.specular.metallicoffset
// @param 33 0 layer0.specular.sqrtroughness
// @param 34 0 layer0.specular.basecolortintoffset
// @param 35 0 layer0.specular.diffuseintensity
// @param 41 0 layer0.normalmap.intensity
// @param 53 0 layer0.normalmap.uvtransform.uscale
// @param 54 0 layer0.normalmap.uvtransform.vscale
// @param 55 0 layer0.normalmap.uvtransform.uoffset
// @param 56 0 layer0.normalmap.uvtransform.voffset
// @param 58 0 layer0.normalmap.uvtransform.scrollspeed
// @param 128 0 layer1.basecolor.tint
// @param 129 1 layer1.basecolor.tint
// @param 130 2 layer1.basecolor.tint
// @param 131 0 layer1.basecolor.intensity
// @param 148 0 layer1.specular.metallicoffset
// @param 149 0 layer1.specular.sqrtroughness
// @param 150 0 layer1.specular.basecolortintoffset
// @param 151 0 layer1.specular.diffuseintensity
// @param 157 0 layer1.normalmap.intensity
// @param 205 0 layer1.layerblend.blendfade
// @param 216 0 layer1.layerblend.customheightscale
// @param 217 0 layer1.layerblend.customheightoffset
// @param 218 0 layer1.layerblend.invertcustomheight
// @param 221 0 layer1.layerblend.blendweightscale
// @param 222 0 layer1.layerblend.blendweightoffset
// @param 224 0 layer1.layerblend.colorblendfactor
// @param 225 0 layer1.layerblend.specularblendfactor
// @param 226 0 layer1.layerblend.normalocclusionblendfactor
// @param 244 0 layer2.basecolor.tint
// @param 245 1 layer2.basecolor.tint
// @param 246 2 layer2.basecolor.tint
// @param 247 0 layer2.basecolor.intensity
// @param 264 0 layer2.specular.metallicoffset
// @param 265 0 layer2.specular.sqrtroughness
// @param 266 0 layer2.specular.basecolortintoffset
// @param 267 0 layer2.specular.diffuseintensity
// @param 273 0 layer2.normalmap.intensity
// @param 321 0 layer2.layerblend.blendfade
// @param 332 0 layer2.layerblend.customheightscale
// @param 333 0 layer2.layerblend.customheightoffset
// @param 334 0 layer2.layerblend.invertcustomheight
// @param 337 0 layer2.layerblend.blendweightscale
// @param 338 0 layer2.layerblend.blendweightoffset
// @param 340 0 layer2.layerblend.colorblendfactor
// @param 341 0 layer2.layerblend.specularblendfactor
// @param 342 0 layer2.layerblend.normalocclusionblendfactor
// @oracle set=15452003B5EDFAB6 element=20 model=static live=1
// 5526a45a7acf's disc with a three-layer surface (ps_15452003B5EDFAB6_e020_51ab52c9a76f.ll :1371-1709). Each layer
// has basecolor, specular, a normal map and height_occlusion (.gb); layers 1-2 a blend mask. Layer 0's normal map is
// at its SUVTransform (matparam 208), layers 1-2 at UV. The layers are 464 bytes apart; layer L's layerblend block
// is at 816 + 464 (L - 1).
#include "body_disc_sh_lightmap.hlsli"

// w = sat((sat(blendweightscale x blend + blendweightoffset) - h) / max(blendfade, 0.001)), with
// h = sat(customheightscale x valid x mask.r + customheightoffset), 1 - h under invertcustomheight (an int test).
float sp51ab_weight(MaterialPass p, uint at, float blend, float mask_r, float valid) {
    const float c = saturate(bp_matparam(p, at + 68u) * blend + bp_matparam(p, at + 72u));
    const float h = saturate(bp_matparam(p, at + 48u) * valid * mask_r + bp_matparam(p, at + 52u));
    const float hv = asuint(bp_matparam(p, at + 56u)) != 0u ? 1.0f - h : h;
    return saturate((c - hv) / max(bp_matparam(p, at + 4u), 0.00100000005f));
}

// The albedo lerps by w x colorblendfactor, the specular terms by w x specularblendfactor, the normal (renormalised)
// and the occlusion pair by w x normalocclusionblendfactor (:1515-1579).
void sp51ab_blend(MaterialPass p, uint at, float w, SpbDslSurface l, float3 ln, float2 locc,
                  inout SpbDslSurface s, inout float3 n, inout float2 occ) {
    const float tc = w * bp_matparam(p, at + 80u);
    const float ts = w * bp_matparam(p, at + 84u);
    const float tn = w * bp_matparam(p, at + 88u);
    s.albedo = s.albedo * (1.0f - tc) + l.albedo * tc;
    s.rough = (1.0f - ts) * s.rough + ts * l.rough;
    s.metal = (1.0f - ts) * s.metal + ts * l.metal;
    s.diffuse_scale = (1.0f - ts) * s.diffuse_scale + ts * l.diffuse_scale;
    s.tint_mix = (1.0f - ts) * s.tint_mix + ts * l.tint_mix;
    const float3 m = n * (1.0f - tn) + ln * tn;
    n = m * rsqrt(dot(m, m));
    occ = occ * (1.0f - tn) + locc * tn;
}

float4 sp_51ab52c9a76f(VSOut i, MaterialPass p) {
    const float slice = float(i.arraytexidx);
    const float valid = uint(slice) != 0xFFFFFFFFu ? 1.0f : 0.0f;
    SpbDslSurface s = spb_dsl_layer(p, valid, bp_tex_array(p, 0u, i.uv, slice).rgb, bp_tex_array(p, 1u, i.uv, slice) * valid,
                                    48u, 128u, 1.0f);
    float3 n = spb_dsl_normal_rg(i, bp_tex_array(p, 2u, spb_dsl_uvtransform(i, p, 208u), slice).rg, valid, bp_matparam(p, 164u));
    float2 occ = bp_tex_array(p, 3u, i.uv, slice).gb * valid;

    const SpbDslSurface s1 = spb_dsl_layer(p, valid, bp_tex_array(p, 4u, i.uv, slice).rgb, bp_tex_array(p, 5u, i.uv, slice) * valid,
                                           512u, 592u, 1.0f);
    const float3 n1 = spb_dsl_normal_rg(i, bp_tex_array(p, 6u, i.uv, slice).rg, valid, bp_matparam(p, 628u));
    const float2 occ1 = bp_tex_array(p, 7u, i.uv, slice).gb * valid;
    const float w1 = sp51ab_weight(p, 816u, i.blend.x, bp_tex_array(p, 8u, i.uv, slice).r, valid);
    sp51ab_blend(p, 816u, w1, s1, n1, occ1, s, n, occ);

    const SpbDslSurface s2 = spb_dsl_layer(p, valid, bp_tex_array(p, 9u, i.uv, slice).rgb, bp_tex_array(p, 10u, i.uv, slice) * valid,
                                           976u, 1056u, 1.0f);
    const float3 n2 = spb_dsl_normal_rg(i, bp_tex_array(p, 11u, i.uv, slice).rg, valid, bp_matparam(p, 1092u));
    const float2 occ2 = bp_tex_array(p, 12u, i.uv, slice).gb * valid;
    const float w2 = sp51ab_weight(p, 1280u, i.blend.y, bp_tex_array(p, 13u, i.uv, slice).r, valid);
    sp51ab_blend(p, 1280u, w2, s2, n2, occ2, s, n, occ);

    return float4(spb_dsl_lit(i, p, s, n, float3(0.0f, 0.0f, 0.0f), RT_LIGHTS_STATIC, occ), 1.0f);
}

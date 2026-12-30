// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// The DECAL volume-lit dynamic bodies with lightmap AO (G-LIT-DECAL-LM-VOL-REFL-MP-2T): a surface, the clustered
// decals over it (body_decal.hlsli), then ef40's volume lighting (spb_vlit_lit). Line numbers are
// ps_D9302CBBF5946107_e000_47204c265e73.ll's. Included by their modules.
#ifndef SPB_VOLUME_DECAL
#define SPB_VOLUME_DECAL

#include "body_volume_lit.hlsli"
#include "body_decal.hlsli"

// :1240-3480. The stock carries roughness twice through the decal loop: the max(r, 0.001) copy lights, the raw one
// sets the probe's lod, and both give lod 0 below 0.001, so one copy is enough.
float4 spb_vlit_decal_lit(VSOut i, BplFrame f, SpvSurface s, float metal_keep) {
    s = spv_decals(i, s, f.n0);
    SpbVlitSurface v;
    v.s.albedo = s.albedo;
    v.s.spec = s.f0;
    v.s.spec_a = s.spec_level;
    v.s.rough = max(s.rough, 0.00100000005f);
    v.s.cavity = 1.0f;
    v.s.metal_keep = metal_keep;
    v.s.n = s.n;
    v.emissive = s.emissive;
    v.ao = s.ao;
    return spb_vlit_lit(i, f, v);
}

// The composite maps every body here shares: albedo x COLOR.rgb, F0 = specular.rgb x specular.a with level
// specular.a, roughness / AO / 1 - metal in the second components map.
SpvSurface spb_vlit_decal_composite(VSOut i, MaterialPass p, BplFrame f, uint k_normal, uint k_albedo, uint k_spec,
                                    uint k_comp) {
    SpvSurface s;
    s.n = bpl_mapped_normal(f, bp_tex(p, k_normal, i.uv).rg);
    const float4 spec = bp_tex(p, k_spec, i.uv);
    const float2 comp = bp_tex(p, k_comp, i.uv).xy;
    s.albedo = bp_tex(p, k_albedo, i.uv).rgb * i.vtxcol;
    s.f0 = spec.rgb * spec.a;
    s.spec_level = spec.a;
    s.rough = comp.x;
    s.ao = comp.y;
    s.emissive = float3(0.0f, 0.0f, 0.0f);
    return s;
}

float spb_vlit_decal_metal_keep(MaterialPass p, uint k_comp, VSOut i) {
    return saturate(1.0f - bp_tex(p, k_comp, i.uv).z);
}

// clamp(|1 - (1 - v.n) scale|^power, 0, 1)
float spb_vlit_decal_rim(float vdn, float scale, float power) {
    return min(max(exp2(log2(abs(1.0f - (1.0f - vdn) * scale)) * power), 0.0f), 1.0f);
}

// Body fa8a1b1037 (ps_81BCE9BD0FA77DA1_e000_dd4d81644c27.ll:823-888): the composite surface and one tinted emissive
// map x layer0_emissive_intensity. k 0 normals, 1 emissive, 2 albedo, 3 specular, 4 components.
float4 spb_vlit_decal_emissive(VSOut i, MaterialPass p, float3 tint) {
    const BplFrame f = bpl_frame(i);
    SpvSurface s = spb_vlit_decal_composite(i, p, f, 0u, 2u, 3u, 4u);
    s.emissive = bp_tex(p, 1u, i.uv).rgb * tint * bp_matparam(p, 0u);
    return spb_vlit_decal_lit(i, f, s, spb_vlit_decal_metal_keep(p, 4u, i));
}

// Body 954f3fb17a (:832-968): the composite surface with two rim-brightened emissive layers x k_emissive_scale,
// blended by m = sat(BLEND.x) x sat(layer1_blend_mask_offset + 1); m also lifts the diffuse / probe gain toward 1.
// Each layer is map.rgb (k0 + k1 rim). k 0 normals, 1 layer 0 emissive, 2 layer 1 emissive, 3 albedo, 4 specular,
// 5 components.
float4 spb_vlit_decal_rim2(VSOut i, MaterialPass p, float3 k0a, float3 k0b, float3 k1a, float3 k1b) {
    const BplFrame f = bpl_frame(i);
    SpvSurface s = spb_vlit_decal_composite(i, p, f, 0u, 3u, 4u, 5u);
    const float vdn = dot(f.v, s.n);
    const float rim0 = spb_vlit_decal_rim(vdn, 0.354999989f, 16.4080009f);
    const float rim1 = spb_vlit_decal_rim(vdn, 0.5f, 1.96300006f);
    const float3 e0map = bp_tex(p, 1u, i.uv).rgb;
    const float3 e1map = bp_tex(p, 2u, i.uv).rgb;
    const float scale = bp_matparam(p, 0u);
    const float3 e0 = (e0map * k0b * rim0 + e0map * k0a) * scale;
    const float3 e1 = (e1map * k1b * rim1 + e1map * k1a) * scale;
    const float m = saturate(i.blend.x) * saturate(bp_matparam(p, 4u) + 1.0f);
    s.emissive = e0 * (1.0f - m) + e1 * m;
    const float metal_keep = (1.0f - m) * spb_vlit_decal_metal_keep(p, 5u, i) + m;
    return spb_vlit_decal_lit(i, f, s, metal_keep);
}

// 7d0644ca6a58 (ps_35D273012ED31C7B_e000_7d0644ca6a58.ll:881-1079): rim2's two layers with layer 1's base term x
// layer1_emissive_intensity, then a third layer painted over both by m2 = sat(4 mask.x) x layer2_lighting_blend_alpha x
// sat(BLEND.y): map.rgb (15 rim tint |1 - v.n|^5.072 + layer2_emissive_intensity emissive tint), tints through the
// 2.2 curve. m2 leaves the diffuse / probe gain alone. Params: 0 k_emissive_scale, 1 layer2_lighting_blend_alpha,
// 2 layer1_blend_mask_offset, 3 layer2_emissive_intensity, 4-6 layer2_rim_tint_color, 8-10 layer2_emissive_tint_color,
// 12 layer1_emissive_intensity. k as rim2, plus 6 layer 2 emissive, 7 layer 2 mask.
float4 spb_vlit_decal_rim3(VSOut i, MaterialPass p, float3 k0a, float3 k0b, float3 k1a, float3 k1b) {
    const BplFrame f = bpl_frame(i);
    SpvSurface s = spb_vlit_decal_composite(i, p, f, 0u, 3u, 4u, 5u);
    const float vdn = dot(f.v, s.n);
    const float rim0 = spb_vlit_decal_rim(vdn, 0.354999989f, 16.4080009f);
    const float rim1 = spb_vlit_decal_rim(vdn, 0.5f, 1.96300006f);
    const float rim2 = min(max(exp2(log2(abs(1.0f - vdn)) * 5.07200003f), 0.0f), 1.0f);
    const float3 e0map = bp_tex(p, 1u, i.uv).rgb;
    const float3 e1map = bp_tex(p, 2u, i.uv).rgb;
    const float3 e2map = bp_tex(p, 6u, i.uv).rgb;
    const float scale = bp_matparam(p, 0u);
    const float3 rim_tint = bpl_pow22(float3(bp_matparam(p, 16u), bp_matparam(p, 20u), bp_matparam(p, 24u)));
    const float3 emissive_tint = bpl_pow22(float3(bp_matparam(p, 32u), bp_matparam(p, 36u), bp_matparam(p, 40u)));
    const float3 e0 = (e0map * k0b * rim0 + e0map * k0a) * scale;
    const float3 e1 = (e1map * k1b * rim1 + e1map * k1a * bp_matparam(p, 48u)) * scale;
    const float3 e2 = (e2map * 15.0f * rim_tint * rim2 + bp_matparam(p, 12u) * e2map * emissive_tint) * scale;
    const float m = saturate(i.blend.x) * saturate(bp_matparam(p, 8u) + 1.0f);
    const float m2 = saturate(bp_tex(p, 7u, i.uv).x * 4.0f) * bp_matparam(p, 4u) * saturate(i.blend.y);
    s.emissive = (1.0f - m2) * (e0 * (1.0f - m) + e1 * m) + e2 * m2;
    const float metal_keep = (1.0f - m) * spb_vlit_decal_metal_keep(p, 5u, i) + m;
    return spb_vlit_decal_lit(i, f, s, metal_keep);
}

// Bodies 88ece5e96c (:807-845) and cc4af19f93: no normal map and constant F0 / level / AO. One emissive map at (u, 2v) x
// tint x layer0_emissive_intensity (88ec folds COLOR.rgb into the tint; cc4a reads no COLOR), painted over by
// m = sat(BLEND.x - sat(mask)), which turns the albedo from base to pale, the surface rougher and its emissive to
// layer1_emissive_intensity. k 0 emissive, 1 mask.
float4 spb_vlit_decal_paint_base(VSOut i, MaterialPass p, float3 tint, float3 base) {
    const BplFrame f = bpl_frame(i);
    const float2 uv = float2(i.uv.x, i.uv.y * 2.0f);
    const float3 e0 = tint * bp_tex(p, 0u, uv).rgb * bp_matparam(p, 0u);
    const float m = saturate(i.blend.x - saturate(bp_tex(p, 1u, uv).x));
    SpvSurface s;
    s.n = f.n0;
    s.albedo = (1.0f - m) * base + m * 0.982250869f;
    s.emissive = e0 * (1.0f - m) + m * bp_matparam(p, 4u);
    s.rough = (1.0f - m) * 0.150199994f + m * 0.30430001f;
    s.ao = 1.0f;
    s.spec_level = 0.502099991f;
    s.f0 = float3(0.317348838f, 0.317348838f, 0.317348838f);
    return spb_vlit_decal_lit(i, f, s, 1.0f);
}

// 88ece5e96c: the tint carries COLOR.rgb.
float4 spb_vlit_decal_paint(VSOut i, MaterialPass p, float3 tint) {
    return spb_vlit_decal_paint_base(i, p, i.vtxcol * tint, float3(0.00121408666f, 0.0122864023f, 0.015996227f));
}

#endif

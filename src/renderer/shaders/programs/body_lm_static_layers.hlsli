// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// The lightmapped static composite bodies that layer or replace 6a7cc75817's surface (sps_lm_static_detail):
// included by their modules. Each keeps 89ef13630939's lighting (bpl_composite_lit + sps_dir_light) unchanged.
#ifndef SPB_LM_STATIC_LAYERS
#define SPB_LM_STATIC_LAYERS
#include "body_layer_surfaces.hlsli"

// sat(c - sat(mask * 0.75 + 0.32)): a layer's weight from its vertex-colour channel and the shared mask.
float spb_layer_weight(float c, float mask) { return saturate(c - saturate(mask * 0.75f + 0.319999993f)); }

// Body 888222f58b (ps_A6B79901622E05D7_e000_53ddee3d9b12.ll): 89ef's detail normal, then three layers by BLEND.xyz
// (:852-916). Every layer takes the same mask (slot 34 .x) and the same tangent-space normal (slot 35), so a layer
// lerps the unnormalised tangent-space normal toward it, and cavity and metal_keep toward 1 (:979-1023). Each layer
// also lerps an emissive colour in, faded in over 2-5 m and out over 30-35 m (:961-1029); that emissive replaces
// 89ef's zero one (:1952-1954). k 0 = composite_diffuse, 1 = composite_specular, 2 = composite_components,
// 3 = composite_normals, 4 = the wave normal (uv / 2), 5 = the layer mask, 6 = the layer normal.
float4 spb_lm_static_layers3(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    float3 r = bpl_detail_ts(bp_tex(p, 3u, i.uv).rg, bp_tex(p, 4u, i.uv * 0.5f).rg);
    const float2 lxy = bpl_unpack_xy(bp_tex(p, 6u, i.uv).rg);
    const float3 layer_n = float3(lxy, bpl_unpack_z(lxy));
    const float mask = bp_tex(p, 5u, i.uv).x;
    const float3 w = float3(spb_layer_weight(i.blend.x, mask), spb_layer_weight(i.blend.y, mask),
                            spb_layer_weight(i.blend.z, mask));
    [unroll] for (uint l = 0u; l < 3u; ++l) r = (1.0f - w[l]) * r + w[l] * layer_n;
    const float3 nw = r.x * f.t + r.y * f.b + r.z * f.n0;
    BplSurface s = bpl_composite_surface(i, p, nw * rsqrt(dot(nw, nw)));

    const float fade = (1.0f - saturate((f.dist - 30.0f) * 0.200000003f)) * saturate((f.dist - 2.0f) * 0.333333343f);
    // Layer 0's blue is pow(0, 2.2) = 0 (:961-963).
    const float3 layer_emissive[3] = { float3(1.0f, 0.186988786f, 0.0f),
                                       float3(0.045759201f, 0.350584388f, 0.361336112f),
                                       float3(1.0f, 0.234895214f, 0.383774906f) };
    float3 emissive = float3(0.0f, 0.0f, 0.0f);
    [unroll] for (uint k = 0u; k < 3u; ++k) {
        s.cavity = (1.0f - w[k]) * s.cavity + w[k];
        s.metal_keep = (1.0f - w[k]) * s.metal_keep + w[k];
        emissive = emissive * (1.0f - w[k]) + fade * layer_emissive[k] * w[k];
    }
    return bpl_composite_lit(i, f, s, emissive, sps_dir_light(i, s, camera_pos, bpl_dir_occ(i)));
}

// Body f4ad356829 (ps_21DCEB9FF8A2F9B3_e000_0615d38f8d00.ll): two full composite layers blended by
// w = sat((BLEND.x - sat(mask.x)) * gain), the mask at uv * mask_scale (:909-913). Each layer's normal is 89ef's detail
// normal on its own base map with the shared wave map; the tangent-space normals lerp, then go to world (:914-942).
// Albedo, F0 (rgb * a), a, roughness, cavity and metal_keep lerp alike (:971-1015). k 0-3 = layer 0's diffuse,
// specular, components, normals; 4 = the wave normal (uv / 2); 5-8 = layer 1's; 9 = the mask.
// spb_lm_static_blend2_raised adds `raise` to the mask before its saturate (abc8d2e10e: 0.31).
float4 spb_lm_static_blend2_raised(VSOut i, MaterialPass p, float2 mask_scale, float raise, float gain) {
    const BplFrame f = bpl_frame(i);
    const BplSurface s = spb_blend2_surface(i, p, f, mask_scale, raise, gain);
    return bpl_composite_lit(i, f, s, float3(0.0f, 0.0f, 0.0f), sps_dir_light(i, s, camera_pos, bpl_dir_occ(i)));
}

float4 spb_lm_static_blend2(VSOut i, MaterialPass p, float2 mask_scale, float gain) {
    return spb_lm_static_blend2_raised(i, p, mask_scale, 0.0f, gain);
}

// Body 6ccf743a62 (ps_33B76B6F7F14EA2F_e000_9ab9c79b2b5c.ll): every map at (u, 2v), the plain mapped normal (no
// detail map, :772-804), and an emissive map * COLOR.rgb * layer0_emissive_intensity * sat(tint)^2.2 (:805-848). The
// stock samples the emissive map through sampler_1 (s1), the others through sampler_0; bp_tex has one sampler.
// k 0 = composite_diffuse, 1 = composite_specular, 2 = composite_components, 3 = composite_normals, 4 = emissive.
// `tinted` false: the variant without the intensity * tint factor (emissive map * COLOR.rgb only).
float4 spb_lm_static_emissive_v2_k(VSOut i, MaterialPass p, bool tinted) {
    const BplFrame f = bpl_frame(i);
    const float2 uv = float2(i.uv.x, i.uv.y * 2.0f);
    const BplSurface s = bpl_composite_surface_at(i, p, uv, bpl_mapped_normal(f, bp_tex(p, 3u, uv).rg));
    float3 emissive = bp_tex(p, 4u, uv).rgb * i.vtxcol;
    if (tinted) {
        const float3 tint = bpl_pow22(float3(bp_matparam(p, 16u), bp_matparam(p, 20u), bp_matparam(p, 24u)));
        emissive = emissive * bp_matparam(p, 0u) * tint;
    }
    return bpl_composite_lit(i, f, s, emissive, sps_dir_light(i, s, camera_pos, bpl_dir_occ(i)));
}

float4 spb_lm_static_emissive_v2(VSOut i, MaterialPass p) { return spb_lm_static_emissive_v2_k(i, p, true); }

// fabd4bb34511 (ps_8EE00456AB3D15E5_e000_fabd4bb34511.ll): 6ccf743a62's surface with every map at uv and no
// emissive map, so only the decals bring emissive. k 0-3 as in spb_lm_static_emissive_v2_k.
float4 spb_lm_static_plain_v2(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const BplSurface s = bpl_composite_surface_at(i, p, i.uv, bpl_mapped_normal(f, bp_tex(p, 3u, i.uv).rg));
    return bpl_composite_lit(i, f, s, float3(0.0f, 0.0f, 0.0f), sps_dir_light(i, s, camera_pos, bpl_dir_occ(i)));
}

#endif

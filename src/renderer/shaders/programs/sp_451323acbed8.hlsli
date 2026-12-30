// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=451323acbed8 fn=sp_451323acbed8
// @slots 19,17,20,18
// @param 0 0 layer2_emissive_tint_color
// @param 1 1 layer2_emissive_tint_color
// @param 2 2 layer2_emissive_tint_color
// @param 3 3 layer2_emissive_tint_color
// @param 4 0 layer1_emissive_tint_color
// @param 5 1 layer1_emissive_tint_color
// @param 6 2 layer1_emissive_tint_color
// @param 7 3 layer1_emissive_tint_color
// @param 8 0 layer1_blend_mask_voffset
// @oracle set=9BAE562C28E039FB element=0 model=vlit_depth live=1
// ps_9BAE562C28E039FB_e000_451323acbed8.ll: f99c0fd7b123's lighting (spb_vlit_soft_1t) under two emissive layers and
// no COLOR input or depth fade. Layer 1 (m1 = sat(BLEND.x) sat(mask), x (1 - sat(BLEND.y))): 20 x k 0 x pow22(tint1),
// k 0 scrolled by (0, t). Layer 2 (sat(BLEND.y)): 4 x k 1 x k 2 x pow22(tint2), k 2 at 0.4 uv + (0.1854, 0.5706) t.
// The albedo is grey, m1 (1 - by) + by. Alpha = m1 (1 - by) sat(k0.a^2.2 tint1.a^2.2) + by sat(k1.a^2.2 k2.a^2.2
// tint2.a^2.2), discard at <= 1e-4 (:536-781). k 3 = layer 1's mask at (u, v + layer1_blend_mask_voffset).
// Not modelled: the decal clusters, SV_Target1.
#include "body_volume_lit.hlsli"

float4 sp_451323acbed8(VSOut i, MaterialPass p) {
    const float t = spv_time();
    const float4 a = bp_tex(p, 0u, float2(i.uv.x, t + i.uv.y));
    const float4 b = bp_tex(p, 1u, i.uv);
    const float4 c = bp_tex(p, 2u, float2(t * 0.185410202f + i.uv.x * 0.400000006f, t * 0.570633948f + i.uv.y * 0.400000006f));
    const float mask = bp_tex(p, 3u, float2(i.uv.x, bp_matparam(p, 32u) + i.uv.y)).r;
    const float4 tint2 = float4(bp_matparam(p, 0u), bp_matparam(p, 4u), bp_matparam(p, 8u), bp_matparam(p, 12u));
    const float4 tint1 = float4(bp_matparam(p, 16u), bp_matparam(p, 20u), bp_matparam(p, 24u), bp_matparam(p, 28u));

    const float m1 = saturate(i.blend.x) * saturate(mask);
    const float by = saturate(i.blend.y);
    const float w1 = m1 * (1.0f - by);
    const float a1 = saturate(bpl_pow22(a.a) * bpl_pow22(tint1.a));
    const float a2 = saturate(bpl_pow22(b.a) * bpl_pow22(c.a) * bpl_pow22(tint2.a));
    const float alpha = w1 * a1 + by * a2;
    if (!(alpha > 9.99999975e-05f)) discard;
    const float3 glow = a.rgb * 20.0f * bpl_pow22(tint1.rgb) * w1 + b.rgb * 4.0f * c.rgb * bpl_pow22(tint2.rgb) * by;
    const float grey = w1 + by;

    const float3 n = i.normal * rsqrt(dot(i.normal, i.normal));
    const float3 eye = camera_pos;
    BplSurface s;
    s.albedo = float3(grey, grey, grey);
    s.spec = float3(0.0f, 0.0f, 0.0f);
    s.spec_a = 0.0f;
    s.rough = 1.0f;
    s.cavity = 1.0f;
    s.metal_keep = 1.0f;
    s.n = n;
    const SpbVlitVolume vol = spb_vlit_volume(i);
    const float3 luv = spv_lightuv(i);
    const float occ = saturate((any(luv != 0.0f) ? spb_vlit_ao(i, 0u, luv).x * 2.50662827f : 2.50662827f) * 0.398942292f);
    const float3 ambient = s.albedo * 0.318309873f * occ * spv_ggx_irradiance_intensity() * spb_vlit_diffuse(vol, n) *
                           spv_world_ambient_irradiance();
    const float3 rgb = spb_vlit_dir_light(i, s, eye, vol.shadows.x, RT_LIGHTS_VOLUME) +
                       bpl_punctual_lights(i, s, eye, vol.shadows.y, RT_LIGHTS_VOLUME) + ambient + bp_emissive(glow);
    return float4(min(max(rgb, 0.0f), 11000.0f), max(alpha, 0.0f));
}

// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// The W06 volume-lit dynamic bodies (G-LIT-LM-VOL-REFL-MP): spb_vlit_lit around their own surfaces. Included by
// their modules.
#ifndef SPB_W06V
#define SPB_W06V

#include "body_volume_lit.hlsli"

// Body 041e885b7f (ps_443DD47051F69DA1_e000_d6f7ad7407a9.ll:716-791): a glowing shell with no albedo and no normal
// map. F0 = map 1 x 0.01 at roughness 0.44721 on the vertex normal; the emissive is map 0 x 0.1 x
// pow(layer0_emissive_tint_color.rgb, 2.2) plus map 2 x (1, 10 pow(0, 2.2) = 0, 0.2158) under the rim
// pow(|1 - 0.52 (1 - v.n)|, 16.12). Alpha = sat(pow(map 0.a, 2.2) x pow(tint.a, 2.2)). The volume lighting gates
// lights by class 0x10 and clamps rgb at 11000. k 0 = emissive map, 1 = specular map, 2 = rim map.
float4 spb_w06v_rim_shell(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float4 glow = bp_tex(p, 0u, i.uv);
    const float3 spec_map = bp_tex(p, 1u, i.uv).rgb;
    const float3 rim_map = bp_tex(p, 2u, i.uv).rgb;
    const float4 tint = float4(bp_matparam(p, 0u), bp_matparam(p, 4u), bp_matparam(p, 8u), bp_matparam(p, 12u));
    const float rim = saturate(exp2(log2(abs(1.0f - (1.0f - dot(f.v, f.n0)) * 0.519999981f)) * 16.1200008f));

    SpbVlitSurface v;
    v.s.albedo = float3(0.0f, 0.0f, 0.0f);
    v.s.spec = spec_map * 0.00999999978f;
    v.s.spec_a = 0.0f;
    v.s.rough = 0.44721001f;
    v.s.cavity = 1.0f;
    v.s.metal_keep = 1.0f;
    v.s.n = f.n0;
    v.emissive = rim * rim_map * float3(1.0f, 0.0f, 0.215764180f) + glow.rgb * 0.100000001f * bpl_pow22(tint.rgb);
    v.ao = 1.0f;
    const float4 c = spb_vlit_lit(i, f, v, RT_LIGHTS_VOLUME);
    return bpl_out(c.rgb, saturate(bpl_pow22(glow.a) * bpl_pow22(tint.a)));
}

// The combat glass (G-LIT-LM-VOL-REFL-MP-2T with SV_Target1): the rim shell's volume lighting on a normal-mapped
// surface with no albedo. Every map is read at uv * uv_scale: k 0 normal, k 1 emissive (x COLOR x emissive_scale x
// pow(tint.rgb, 2.2)), k 2 F0 (x spec_scale), k 3 the transmittance of what is behind (SV_Target1 = sat(map.rgb)).
// Alpha = sat(COLOR.a pow(map 1.a, 2.2) pow(tint.a, 2.2)). Some of them skip the perframe fog.
float4 spb_w06v_glass(VSOut i, MaterialPass p, float2 uv_scale, float spec_scale, float rough, float emissive_scale,
                      bool fog) {
    const BplFrame f = bpl_frame(i);
    const float2 uv = i.uv * uv_scale;
    const float4 glow = bp_tex(p, 1u, uv);
    const float4 tint = float4(bp_matparam(p, 0u), bp_matparam(p, 4u), bp_matparam(p, 8u), bp_matparam(p, 12u));

    SpbVlitSurface v;
    v.s.albedo = float3(0.0f, 0.0f, 0.0f);
    v.s.spec = bp_tex(p, 2u, uv).rgb * spec_scale;
    v.s.spec_a = 0.0f;
    v.s.rough = rough;
    v.s.cavity = 1.0f;
    v.s.metal_keep = 1.0f;
    v.s.n = bpl_mapped_normal(f, bp_tex(p, 0u, uv).rg);
    v.emissive = i.vtxcol * emissive_scale * glow.rgb * bpl_pow22(tint.rgb);
    v.ao = 1.0f;
    const float4 c = spb_vlit_lit(i, f, v, RT_LIGHTS_VOLUME, fog);
    bp_target1 = saturate(bp_tex(p, 3u, uv).rgb);
    return bpl_out(c.rgb, saturate(i.vtxalpha * bpl_pow22(glow.a) * bpl_pow22(tint.a)));
}

#endif

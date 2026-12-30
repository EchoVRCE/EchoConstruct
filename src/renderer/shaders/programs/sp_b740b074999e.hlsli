// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=b740b074999e fn=sp_b740b074999e
// @slots 23,21,22,18,19,20
// @param 0 0 layer1_blend_mask_offset
// @param 4 0 layer0_emissive_tint_color
// @param 5 1 layer0_emissive_tint_color
// @param 6 2 layer0_emissive_tint_color
// @param 7 3 layer0_emissive_tint_color
// @param 8 0 layer1_blend_mask_voffset
// @oracle set=12904FC004C9E475 element=0 model=vlit live=1
// @target1 computed
// ps_12904FC004C9E475_e000_b740b074999e.ll:716-844, the gauss door holo: d6f7ad7407a9's volume-lit shell
// (spb_w06v_rim_shell) without the rim. Emissive = (k 0 x 0.2 x pow22(tint.rgb) + k 2 x (1, 0, 0.2158)) x COLOR.rgb +
// 5 x k 3 x w; k 3 at UV1.zw (i.uv1) distorted by k 4 scrolled with time, w = sat(4 BLEND.x) sat(mp 0 + k 5 .x), k 5
// at (u, v + layer1_blend_mask_voffset) of the distorted uv. F0 = k 1 x 0.01. Alpha = sat(COLOR.a pow22(k 0 .a)
// pow22(tint.a)). SV_Target1 = sat(1 + w). k 0 = emissive, 1 = specular, 2 = mask, 3 = burn, 4 = flow, 5 = direction.
#include "body_w06v.hlsli"

float4 sp_b740b074999e(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float2 scrolled = i.uv1 - shader_time * float2(2.62268318e-10f, 0.00300000003f);
    const float2 distort = bp_tex(p, 4u, scrolled).xy;
    const float2 uv3 = i.uv1 - 0.00999999978f + distort * 0.0199999996f;

    const float4 glow = bp_tex(p, 0u, i.uv);
    const float3 spec_map = bp_tex(p, 1u, i.uv).rgb;
    const float3 mask_map = bp_tex(p, 2u, i.uv).rgb;
    const float3 burn = bp_tex(p, 3u, uv3).rgb;
    const float direction = bp_tex(p, 5u, float2(uv3.x, bp_matparam(p, 32u) + uv3.y)).x;
    const float4 tint = float4(bp_matparam(p, 16u), bp_matparam(p, 20u), bp_matparam(p, 24u), bp_matparam(p, 28u));
    const float w = saturate(i.blend.x * 4.0f) * saturate(bp_matparam(p, 0u) + direction);

    SpbVlitSurface v;
    v.s.albedo = float3(0.0f, 0.0f, 0.0f);
    v.s.spec = spec_map * 0.00999999978f;
    v.s.spec_a = 0.0f;
    v.s.rough = 0.44721001f;
    v.s.cavity = 1.0f;
    v.s.metal_keep = 1.0f;
    v.s.n = f.n0;
    v.emissive = (glow.rgb * 0.200000003f * bpl_pow22(tint.rgb) + mask_map * float3(1.0f, 0.0f, 0.215764180f)) * i.vtxcol +
                 burn * 5.0f * w;
    v.ao = 1.0f;
    const float4 c = spb_vlit_lit(i, f, v, RT_LIGHTS_VOLUME);
    bp_target1 = saturate(1.0f + w).xxx;
    return bpl_out(c.rgb, saturate(i.vtxalpha * bpl_pow22(glow.a) * bpl_pow22(tint.a)));
}

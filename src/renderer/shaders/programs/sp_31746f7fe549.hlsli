// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=31746f7fe549 fn=sp_31746f7fe549
// @slots 16,17,18,19,20,21
// @param 0 0 layer3_blend_mask_voffset
// @param 1 0 layer1_blend_mask_offset
// @param 2 0 layer2_blend_mask_offset
// @param 3 0 layer3_blend_mask_offset
// @oracle set=EB23DC1FF7703D17 element=0 model=unlit live=1
// @target1 computed
// Gauss family D (ps_EB23DC1FF7703D17_e000_31746f7fe549.ll:447-771): three rimmed layers k 0, k 3, k 5 at UV1.xy,
// mixed by w1 = sat(BLEND.x) sat(1 + mp 1) and w2 = sat(BLEND.y) sat(1 + mp 2), plus 5 x k 1 x w3 at UV1.zw (i.uv1)
// distorted by k 2 scrolled with time, w3 = sat(4 BLEND.z) sat(mp 3 + k 4 .x). Then the perframe fog. The stock's
// green terms of the three layers are x pow(0, 2.2) = 0.
float sp_31746f7fe549_rim(float one_minus_vn, float k, float power) {
    return saturate(exp2(log2(abs(1.0f - one_minus_vn * k)) * power));
}

float4 sp_31746f7fe549(VSOut i, MaterialPass p) {
    const float3 to_eye = camera_pos - i.world;
    const float d = sqrt(dot(to_eye, to_eye));
    const float3 n = i.normal * rsqrt(dot(i.normal, i.normal));
    const float one_minus_vn = 1.0f - dot(to_eye / d, n);
    const float rim_a = sp_31746f7fe549_rim(one_minus_vn, 0.119999997f, 1.0f);
    const float rim_b = sp_31746f7fe549_rim(one_minus_vn, 0.119999997f, 10.0f);
    const float rim_c = sp_31746f7fe549_rim(one_minus_vn, 0.25f, 16.1200008f);

    const float2 scrolled = i.uv1 - shader_time * float2(2.62268318e-10f, 0.00300000003f);
    const float2 distort = bp_tex(p, 2u, scrolled).xy;
    const float2 uv3 = i.uv1 - 0.00999999978f + distort * 0.0199999996f;

    const float4 a = bp_tex(p, 0u, i.uv);
    const float4 b = bp_tex(p, 3u, i.uv);
    const float4 c = bp_tex(p, 5u, i.uv);
    const float3 layer_a = float3(a.x * (2.20000005f * rim_a + 0.300000012f), 0.0f,
                                  a.z * (0.474681199f * rim_a + 0.0647292584f));
    const float3 layer_b = float3(b.x * (rim_b + 0.300000012f), 0.0f, b.z * (0.21576418f * rim_b + 0.0647292584f));
    const float3 layer_c = float3(c.x * (rim_c + 0.100000001f), 0.0f, c.z * (0.21576418f * rim_c + 0.0215764176f));
    const float alpha_a = saturate(bpl_pow22(saturate(a.w)));
    const float alpha_b = saturate(bpl_pow22(saturate(b.w)));
    const float alpha_c = saturate(bpl_pow22(saturate(c.w)));

    const float w1 = saturate(i.blend.x) * saturate(bp_matparam(p, 4u) + 1.0f);
    const float w2 = saturate(i.blend.y) * saturate(bp_matparam(p, 8u) + 1.0f);
    const float mask3 = bp_tex(p, 4u, float2(uv3.x, bp_matparam(p, 0u) + uv3.y)).x;
    const float w3 = saturate(i.blend.z * 4.0f) * saturate(bp_matparam(p, 12u) + mask3);

    const float3 rgb = (1.0f - w2) * (layer_a + w1 * layer_b) + w2 * layer_c + 5.0f * bp_tex(p, 1u, uv3).rgb * w3;
    const float alpha = (1.0f - w2) * (w1 * alpha_b + alpha_a) + w2 * alpha_c;
    bp_target1 = saturate((1.0f - w2) * (w1 + 1.0f) + w2 + w3).xxx;
    return bpl_out(bpl_perframe_fog(rgb, d, i.world.y), alpha);
}

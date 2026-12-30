// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=e18be631f2d8 fn=sp_e18be631f2d8
// @slots 16,17,18,19,20,21
// @param 0 0 layer1_blend_mask_scale
// @param 1 0 layer2_emissive_intensity
// @param 2 0 layer2_blend_mask_scale
// @param 4 0 layer2_emissive_tint_color
// @param 5 1 layer2_emissive_tint_color
// @param 6 2 layer2_emissive_tint_color
// @param 8 0 layer1_emissive_tint_color
// @param 9 1 layer1_emissive_tint_color
// @param 10 2 layer1_emissive_tint_color
// @param 12 0 layer1_emissive_intensity
// @oracle set=033A608D559C34A9 element=0 model=unlit live=1
// @target1 computed
// Two masked emissive layers (ps_033A608D559C34A9_e000_e18be631f2d8.ll:440-687). Layer 1: k 4 x tint1 x intensity1 at
// UV1.zw (i.uv1) distorted by k 2 scrolled by 0.05 t, masked by sat(BLEND.x - sat(scale1 k 1 .x)) at the same uv.
// Layer 2: k 3 at UV1.xy scrolled by t x tint2 x intensity2, masked by sat(BLEND.y) sat(scale2 k 0 .x). a = k 5 .a^2.2.
// Then the perframe fog.
float4 sp_e18be631f2d8(VSOut i, MaterialPass p) {
    const float3 to_eye = camera_pos - i.world;
    const float d = sqrt(dot(to_eye, to_eye));

    const float2 distort = bp_tex(p, 2u, float2(i.uv1.x, shader_time * 0.0500000007f + i.uv1.y)).xy;
    const float2 uv_distorted = i.uv1 - 0.170731008f + distort * 0.341462016f;

    const float3 tint1 = bpl_pow22(float3(bp_matparam(p, 32u), bp_matparam(p, 36u), bp_matparam(p, 40u)));
    const float3 tint2 = bpl_pow22(float3(bp_matparam(p, 16u), bp_matparam(p, 20u), bp_matparam(p, 24u)));
    const float3 layer1 = bp_matparam(p, 48u) * bp_tex(p, 4u, uv_distorted).rgb * tint1;
    const float3 layer2 = bp_matparam(p, 4u) * bp_tex(p, 3u, float2(i.uv.x, shader_time + i.uv.y)).rgb * tint2;
    const float mask1 = saturate(i.blend.x - saturate(bp_matparam(p, 0u) * bp_tex(p, 1u, uv_distorted).x));
    const float mask2 = saturate(i.blend.y) * saturate(bp_matparam(p, 8u) * bp_tex(p, 0u, i.uv).x);

    bp_target1 = saturate(mask1 + 1.0f + mask2).xxx;
    const float alpha = saturate(bpl_pow22(bp_tex(p, 5u, i.uv).a));
    return bpl_out(bpl_perframe_fog(layer1 * mask1 + layer2 * mask2, d, i.world.y), alpha);
}

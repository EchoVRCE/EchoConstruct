// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=878698a3e884 fn=sp_878698a3e884
// @slots 16,17,18,19
// @param 0 0 layer1_rim_tint_color
// @param 1 1 layer1_rim_tint_color
// @param 2 2 layer1_rim_tint_color
// @param 3 0 layer2_rim_intensity
// @param 4 0 layer0_rim_tint_color
// @param 5 1 layer0_rim_tint_color
// @param 6 2 layer0_rim_tint_color
// @param 7 0 layer2_emissive_intensity
// @param 8 0 layer2_rim_pow
// @param 9 0 layer2_blend_mask_scale
// @param 10 0 layer2_rim_tint_color
// @param 11 1 layer2_rim_tint_color
// @param 12 2 layer2_rim_tint_color
// @param 13 0 layer2_emissive_tint_color
// @param 14 1 layer2_emissive_tint_color
// @param 15 2 layer2_emissive_tint_color
// @param 16 0 layer0_emissive_intensity
// @param 17 0 layer2_rim_light_intensity
// @param 18 0 layer1_emissive_tint_color
// @param 19 1 layer1_emissive_tint_color
// @param 20 2 layer1_emissive_tint_color
// @param 21 3 layer1_emissive_tint_color
// @param 22 0 layer1_rim_light_intensity
// @param 23 0 layer1_emissive_intensity
// @param 24 0 layer0_emissive_tint_color
// @param 25 1 layer0_emissive_tint_color
// @param 26 2 layer0_emissive_tint_color
// @param 27 3 layer0_emissive_tint_color
// @oracle set=8B78F3CF1115A9EB element=0 model=w04e_packed live=1
// @target1 unit
// G-LIT-MP-2T body 6e3d14f7b3, a dynamic mesh (ps_8B78F3CF1115A9EB_e000_878698a3e884.ll:162-596): three rim-lit
// emissive layers, then the perframe fog. k 0 = the shield emissive (UV1.xy), k 1 = the scrolling emissive at
// (u - t, 4 v - t * 4.37e-8), k 2 = the distortion mask (.r), k 3 = the flow map (.rg, at UV1.zw + (0, 0.05 t)) that
// displaces the mask's UV1.zw. Layer 0 (weight 1 - sat(BLEND.x)) fades out over 6-12 m, its rim over 4-10 m; layer 1
// weighs sat(BLEND.x); layer 2 (rim + flat emissive, no alpha) is added by sat(BLEND.y) * sat(scale * mask). No discard.
// The matparamcb reads 28 dwords over 0..39, past the 28-dword table, so the @param lines pack them into 0..27 in
// stock offset order and the reads below use the packed dwords (byte offset 4 x packed dword).
// [I] UV1.zw is the VS's TEXCOORD1; it aliases TEXCOORD0 on 3,769 / 3,879 corpus mesh rows (mesh_encoder.cpp), so
// those taps use i.uv. SV_Target1 (sat(1 + layer 2 weight)) is not modelled.
float4 sp_878698a3e884(VSOut i, MaterialPass p) {
    const float3 d = camera_pos - i.world;
    const float dist = sqrt(dot(d, d));
    const float3 v = d / dist;
    const float3 n = rsqrt(dot(i.normal, i.normal)) * i.normal;
    const float2 flow = bp_tex(p, 3u, float2(i.uv.x, i.uv.y + shader_time * 0.0500000007f)).rg;
    const float2 scroll_uv = float2(i.uv.x - shader_time, i.uv.y * 4.0f - shader_time * 4.37113883e-08f);
    const float4 s0 = bp_tex(p, 1u, scroll_uv);
    const float4 e1 = bp_tex(p, 0u, i.uv);
    const float3 s0_rim = bp_tex(p, 1u, scroll_uv).rgb;
    const float3 e1_rim = bp_tex(p, 0u, i.uv).rgb;
    const float mask = bp_tex(p, 2u, float2(i.uv.x - 0.170731008f + flow.x * 0.341462016f,
                                             i.uv.y - 0.170731008f + flow.y * 0.341462016f)).r;
    const float4 tint0 = float4(bp_matparam(p, 96u), bp_matparam(p, 100u), bp_matparam(p, 104u), bp_matparam(p, 108u));
    const float4 tint1 = float4(bp_matparam(p, 72u), bp_matparam(p, 76u), bp_matparam(p, 80u), bp_matparam(p, 84u));
    const float3 tint2 = float3(bp_matparam(p, 52u), bp_matparam(p, 56u), bp_matparam(p, 60u));
    const float3 rim_tint0 = float3(bp_matparam(p, 16u), bp_matparam(p, 20u), bp_matparam(p, 24u));
    const float3 rim_tint1 = float3(bp_matparam(p, 0u), bp_matparam(p, 4u), bp_matparam(p, 8u));
    const float3 rim_tint2 = float3(bp_matparam(p, 40u), bp_matparam(p, 44u), bp_matparam(p, 48u));
    const float omd = 1.0f - dot(v, n);
    const float fade_far = 1.0f - saturate((dist - 6.0f) * 0.166666672f);
    const float fade_near = 1.0f - saturate((dist - 4.0f) * 0.166666672f);
    const float rim0 = min(max(exp2(log2(abs(omd * 0.779999971f)) * 1.46800005f), 0.0f), 1.0f);
    const float rim1 = min(max(exp2(log2(abs(omd)) * 2.01799989f), 0.0f), 1.0f);
    const float rim2 = min(max(exp2(log2(abs(omd * bp_matparam(p, 12u))) * bp_matparam(p, 32u)), 0.0f), 1.0f);   // layer2_rim_intensity, _pow

    const float3 c0 = ((bp_matparam(p, 64u) * s0.rgb) * bpl_pow22(tint0.rgb)) * fade_far;   // layer0_emissive_intensity
    const float3 r0 = ((s0_rim * 10.0f) * bpl_pow22(rim_tint0)) * (fade_near * rim0);
    const float3 l0 = i.vtxcol * (r0 + bp_emissive(c0));
    const float a0 = saturate((i.vtxalpha * bpu_pow22(s0.a)) * bpu_pow22(tint0.a));

    const float3 c1 = (bp_matparam(p, 92u) * e1.rgb) * bpl_pow22(tint1.rgb);               // layer1_emissive_intensity
    const float3 r1 = (((e1_rim * i.vtxcol) * bp_matparam(p, 88u)) * bpl_pow22(rim_tint1)) * rim1;   // layer1_rim_light_intensity
    const float a1 = saturate(bpu_pow22(e1.a) * bpu_pow22(tint1.a));

    const float3 l2 = (bpl_pow22(rim_tint2) * bp_matparam(p, 68u)) * rim2                  // layer2_rim_light_intensity
                    + bp_emissive(bpl_pow22(tint2) * bp_matparam(p, 28u));                   // layer2_emissive_intensity
    const float w1 = saturate(i.blend.x);
    const float w2 = saturate(i.blend.y) * saturate(bp_matparam(p, 36u) * mask);              // layer2_blend_mask_scale

    const float3 rgb = ((1.0f - w1) * l0 + w1 * (bp_emissive(c1) + r1)) + w2 * l2;
    const float a = (1.0f - w1) * a0 + w1 * a1;
    return bpu_out(bpl_perframe_fog(rgb, dist, i.world.y), a);
}

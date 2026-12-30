// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=33596a9ce124 fn=sp_33596a9ce124
// @slots 15
// @param 0 0 layer1_blend_mask_scale
// @param 1 0 layer2_emissive_intensity
// @param 2 0 layer2_blend_mask_scale
// @param 4 0 layer2_emissive_tint_color
// @param 5 1 layer2_emissive_tint_color
// @param 6 2 layer2_emissive_tint_color
// @param 7 3 layer2_emissive_tint_color
// @param 8 0 k_alpha
// @param 9 0 layer0_emissive_intensity
// @param 12 0 layer1_emissive_tint_color
// @param 13 1 layer1_emissive_tint_color
// @param 14 2 layer1_emissive_tint_color
// @param 15 3 layer1_emissive_tint_color
// @param 16 0 layer1_emissive_intensity
// @oracle set=38FD6521842F51DF element=0 model=unlit live=1
// body a8baec9c79 (ps_38FD6521842F51DF_e000_33596a9ce124.ll:151-334): three layers of the one emissive map at uv, each tap's alpha
// times COLOR.a; layer 0 = rgb * 0.157281086f * layer0_emissive_intensity, layers 1-2 = intensity * rgb * tint^2.2 with
// alpha * tint.a^2.2. Every alpha * k_alpha^2.2; blended by sat(BLEND.x/y) * sat(layerN_blend_mask_scale); rgb * COLOR.rgb.
float4 sp_33596a9ce124(VSOut i, MaterialPass p) {
    const float4 s0 = bp_tex(p, 0u, i.uv);
    const float4 s1 = bp_tex(p, 0u, i.uv);
    const float4 s2 = bp_tex(p, 0u, i.uv);
    const float alpha_k = bpu_pow22(bp_matparam(p, 32u));                       // k_alpha
    const float4 tint1 = float4(bp_matparam(p, 48u), bp_matparam(p, 52u), bp_matparam(p, 56u), bp_matparam(p, 60u));
    const float4 tint2 = float4(bp_matparam(p, 16u), bp_matparam(p, 20u), bp_matparam(p, 24u), bp_matparam(p, 28u));
    const float a0 = saturate((i.vtxalpha * bpu_pow22(s0.a)) * alpha_k);
    const float a1 = saturate(((i.vtxalpha * bpu_pow22(s1.a)) * bpu_pow22(tint1.a)) * alpha_k);
    const float a2 = saturate(((i.vtxalpha * bpu_pow22(s2.a)) * bpu_pow22(tint2.a)) * alpha_k);
    const float3 c1 = (bp_matparam(p, 64u) * s1.rgb) * bpl_pow22(tint1.rgb);   // layer1_emissive_intensity
    const float3 c2 = (bp_matparam(p, 4u) * s2.rgb) * bpl_pow22(tint2.rgb);    // layer2_emissive_intensity
    const float w1 = saturate(i.blend.x) * saturate(bp_matparam(p, 0u));
    const float w2 = saturate(i.blend.y) * saturate(bp_matparam(p, 8u));
    const float3 c0 = ((s0.rgb * 0.157281086f) * bp_matparam(p, 36u)) * (1.0f - w1);   // layer0_emissive_intensity
    const float3 rgb = (1.0f - w2) * (c0 + c1 * w1) + c2 * w2;
    const float a = (1.0f - w2) * ((1.0f - w1) * a0 + w1 * a1) + w2 * a2;
    if (a <= 9.99999975e-05f) discard;
    return bpu_out(bp_emissive(rgb * i.vtxcol), a);
}

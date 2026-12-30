// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=b0a02e4e9928 fn=sp_b0a02e4e9928
// @slots 15,16,17
// @param 0 0 layer1_blend_mask_offset
// @param 1 0 layer2_emissive_intensity
// @param 4 0 layer2_emissive_tint_color
// @param 5 1 layer2_emissive_tint_color
// @param 6 2 layer2_emissive_tint_color
// @param 8 0 layer2_blend_mask_offset
// @param 9 0 k_alpha
// @param 12 0 layer1_emissive_tint_color
// @param 13 1 layer1_emissive_tint_color
// @param 14 2 layer1_emissive_tint_color
// @param 15 3 layer1_emissive_tint_color
// @param 16 0 layer1_emissive_intensity
// @oracle set=C234BB7805E29913 element=0 model=w04e live=1
// G-UNLIT-MP-1T body 28a7e1f340, a dynamic mesh (ps_C234BB7805E29913_e000_b0a02e4e9928.ll:152-306). k 0 = the blend
// mask (.r, at UV1.xy), k 1 = the emissive (UV1.xy), k 2 = the icon emissive (UV1.zw). Layer 0 gives only alpha,
// sat(k_alpha^2.2); layer 1 = emissive * tint^2.2 * intensity, weighted by sat(BLEND.x) * sat(offset + mask.r);
// layer 2 = icon * tint^2.2 * intensity, weighted by sat(BLEND.y) * sat(offset + 1), is added and has no alpha.
// [I] UV1.zw is the VS's TEXCOORD1; the preview has one UV set and TEXCOORD1 aliases TEXCOORD0 on 3,769 / 3,879
// corpus mesh rows (mesh_encoder.cpp), so the icon is sampled at i.uv.
// [I] the stock samples the two emissive maps through sampler_1 (s1) and the mask through sampler_0; bp_tex has one.
float4 sp_b0a02e4e9928(VSOut i, MaterialPass p) {
    const float4 emi = bp_tex(p, 1u, i.uv);
    const float3 icon = bp_tex(p, 2u, i.uv).rgb;
    const float mask = bp_tex(p, 0u, i.uv).r;
    const float4 tint1 = float4(bp_matparam(p, 48u), bp_matparam(p, 52u), bp_matparam(p, 56u), bp_matparam(p, 60u));
    const float3 tint2 = float3(bp_matparam(p, 16u), bp_matparam(p, 20u), bp_matparam(p, 24u));
    const float alpha_k = bpu_pow22(bp_matparam(p, 36u));                        // k_alpha
    const float a0 = saturate(alpha_k);
    const float a1 = saturate(((i.vtxalpha * bpu_pow22(emi.a)) * bpu_pow22(tint1.a)) * alpha_k);
    const float w1 = saturate(i.blend.x) * saturate(bp_matparam(p, 0u) + mask);
    const float w2 = saturate(i.blend.y) * saturate(bp_matparam(p, 32u) + 1.0f);
    const float3 c1 = ((bp_matparam(p, 64u) * emi.rgb) * bpl_pow22(tint1.rgb)) * w1;   // layer1_emissive_intensity
    const float3 c2 = ((bp_matparam(p, 4u) * icon) * bpl_pow22(tint2)) * w2;         // layer2_emissive_intensity
    const float a = (1.0f - w1) * a0 + w1 * a1;
    if (a <= 9.99999975e-05f) discard;   // fcmp ugt: NaN keeps the pixel
    return bpu_out(bp_emissive((c2 + c1) * i.vtxcol), a);
}

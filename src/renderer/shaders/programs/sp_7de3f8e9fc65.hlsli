// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=7de3f8e9fc65 fn=sp_7de3f8e9fc65
// @slots 16,15
// @param 0 0 layer3_emissive_intensity
// @param 1 0 layer1_blend_mask_offset
// @param 2 0 layer2_emissive_intensity
// @param 3 0 layer2_blend_mask_offset
// @param 4 0 k_alpha
// @param 5 0 layer0_emissive_intensity
// @param 6 0 layer1_emissive_intensity
// @param 7 0 layer3_blend_mask_offset
// @oracle set=C8453D4498049555 element=0 model=unlit live=1
// A four-layer holo projector (ps_C8453D4498049555_e000_7de3f8e9fc65.ll:151-337): layer n is emi.rgb x k n x intensity n,
// laid over the sum so far by w1 = sat(BLEND.x) sat(offset 1 + mask.r), w2 = sat(offset 2 + mask.r),
// w3 = sat(BLEND.z) sat(offset 3 + mask.r); then x COLOR.rgb. Every layer's alpha is
// sat(COLOR.a x sat(emi.a)^2.2 x sat(k_alpha)^2.2), so the blended alpha is that value. k 0 = emi, k 1 = the mask.
float4 sp_7de3f8e9fc65(VSOut i, MaterialPass p) {
    const float4 e = bp_tex(p, 0u, i.uv);
    const float m = bp_tex(p, 1u, i.uv).r;
    const float a = saturate((i.vtxalpha * bpu_pow22(e.a)) * bpu_pow22(bp_matparam(p, 16u)));
    if (a <= 9.99999975e-05f) discard;   // fcmp ugt: NaN keeps the pixel
    const float w1 = saturate(i.blend.x) * saturate(bp_matparam(p, 4u) + m);
    const float w2 = saturate(bp_matparam(p, 12u) + m);
    const float w3 = saturate(i.blend.z) * saturate(bp_matparam(p, 28u) + m);
    float3 c = (e.rgb * 0.431340337f) * bp_matparam(p, 20u) * (1.0f - w1)
             + (e.rgb * float3(0.0697269514f, 0.50543195f, 1.0f)) * bp_matparam(p, 24u) * w1;
    c = c * (1.0f - w2) + (e.rgb * float3(1.0f, 0.431340337f, 0.186988786f)) * bp_matparam(p, 8u) * w2;
    c = c * (1.0f - w3) + (e.rgb * float3(1.0f, 0.180144697f, 0.27583313f)) * bp_matparam(p, 0u) * w3;
    return bpu_out(c * i.vtxcol, a);
}

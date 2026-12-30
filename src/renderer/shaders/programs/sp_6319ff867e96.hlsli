// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=6319ff867e96 fn=sp_6319ff867e96
// @slots 15
// @param 0 0 layer1_blend_mask_offset
// @param 1 0 layer0_emissive_intensity
// @param 4 0 layer1_emissive_tint_color
// @param 5 1 layer1_emissive_tint_color
// @param 6 2 layer1_emissive_tint_color
// @param 7 3 layer1_emissive_tint_color
// @param 8 0 layer1_emissive_intensity
// @param 12 0 layer0_emissive_tint_color
// @param 13 1 layer0_emissive_tint_color
// @param 14 2 layer0_emissive_tint_color
// @param 15 3 layer0_emissive_tint_color
// @oracle set=19F42C17166F3A8F element=0 model=unlit live=1
// G-UNLIT-MP-1T body 98aa68f988, a dynamic mesh (ps_19F42C17166F3A8F_e000_6319ff867e96.ll:1-121). One emissive map
// (k 0, slot 15, at UV1) drives both layers: layer 0 = emi * tint0^2.2 * intensity0 with alpha sat(emi.a^2.2 *
// tint0.a^2.2); layer 1 the same with tint1 / intensity1, weighted by w = sat(BLEND.x) * sat(offset + 1). Discarded at
// alpha <= 1e-4. [I] UV1 is sampled at i.uv (see body_w06u.hlsli).
float4 sp_6319ff867e96(VSOut i, MaterialPass p) {
    const float4 e = bp_tex(p, 0u, i.uv);
    const float4 tint0 = float4(bp_matparam(p, 48u), bp_matparam(p, 52u), bp_matparam(p, 56u), bp_matparam(p, 60u));
    const float4 tint1 = float4(bp_matparam(p, 16u), bp_matparam(p, 20u), bp_matparam(p, 24u), bp_matparam(p, 28u));
    const float a0 = saturate(bpu_pow22(e.a) * bpu_pow22(tint0.a));
    const float a1 = saturate(bpu_pow22(e.a) * bpu_pow22(tint1.a));
    const float w = saturate(i.blend.x) * saturate(bp_matparam(p, 0u) + 1.0f);
    const float3 c0 = ((bp_matparam(p, 4u) * e.rgb) * bpl_pow22(tint0.rgb)) * (1.0f - w);
    const float3 c1 = ((bp_matparam(p, 32u) * e.rgb) * bpl_pow22(tint1.rgb)) * w;
    const float a = (1.0f - w) * a0 + w * a1;
    if (!(a > 9.99999975e-05f)) discard;   // fcmp ugt: NaN keeps the pixel
    return bpu_out(bp_emissive(c0 + c1), a);
}

// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=80cbece43181 fn=sp_80cbece43181
// @slots 15
// @param 0 0 layer1_blend_mask_scale
// @param 1 0 layer2_emissive_intensity
// @param 2 0 layer2_blend_mask_scale
// @param 3 0 k_alpha
// @param 4 0 layer0_emissive_intensity
// @param 5 0 layer1_emissive_intensity
// @oracle set=6D79AC7E15EA527B element=0 model=small3 live=1
// G-UNLIT-MP-1T body 842cbd6742, a dynamic mesh (ps_6D79AC7E15EA527B_e000_80cbece43181.ll:149-286): three emissive
// layers tinting one map at uv * (1, 8), blended by BLEND.x / .y times their mask scales, times COLOR.rgb.
// Each layer's alpha is the same sample's, so the layer alphas agree.
float4 sp_80cbece43181(VSOut i, MaterialPass p) {
    const float4 t = bp_tex(p, 0u, float2(i.uv.x, i.uv.y * 8.0f));
    const float a = saturate((i.vtxalpha * bpu_pow22(t.a)) * bpu_pow22(bp_matparam(p, 12u)));
    const float m1 = saturate(bp_matparam(p, 0u)) * saturate(i.blend.x);
    const float m2 = saturate(bp_matparam(p, 8u)) * saturate(i.blend.y);
    const float3 l0 = t.rgb * 0.157281086f * bp_matparam(p, 16u);
    const float3 l1 = t.rgb * float3(0.0697269514f, 0.50543195f, 1.0f) * bp_matparam(p, 20u);
    const float3 l2 = t.rgb * float3(1.0f, 0.234895214f, 0.0581872649f) * bp_matparam(p, 4u);
    const float3 rgb = (1.0f - m2) * (l0 * (1.0f - m1) + l1 * m1) + l2 * m2;
    const float alpha = (1.0f - m2) * ((1.0f - m1) * a + m1 * a) + m2 * a;
    if (alpha <= 9.99999975e-05f) discard;   // fcmp ugt: NaN keeps the pixel
    return bpu_out(bp_emissive(rgb * i.vtxcol), alpha);
}

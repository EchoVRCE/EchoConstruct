// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
#ifndef SPB_UNLIT_RIM2
#define SPB_UNLIT_RIM2
// Body of ps_CB32EDA55B851779_e000_9d5586d83aae.ll (and c321155a56c5, d0522e50f3d0): two unlit emissive layers.
// Layer 0: map A (k 0) x tint0 plus map C (k 2) x rim_tint0 x clamp(|1 - 0.718 (1 - v.n)|^16.41); layer 1: map B
// (k 1) x b_tint (one channel 1, unscaled in the stock) x layer1_emissive_intensity plus C x rim_tint1 x clamp(|1 - 0.82 (1 - v.n)|^17.47).
// Both x k_emissive_scale, mixed by w = sat(BLEND.x) x sat(layer1_blend_mask_offset + 1); alpha mixes A.a^2.2 and
// B.a^2.2 alike; discard at <= 1e-4. matparam dword 0 k_emissive_scale, 1 layer1_blend_mask_offset,
// 2 layer1_emissive_intensity.
float spb_unlit_rim2_rim(float one_minus_ndv, float scale, float power) {
    return min(max(exp2(log2(abs(1.0f - one_minus_ndv * scale)) * power), 0.0f), 1.0f);
}

float4 spb_unlit_rim2(VSOut i, MaterialPass p, float3 tint0, float3 rim_tint0, float3 b_tint, float3 rim_tint1) {
    const float3 to_eye = camera_pos - i.world;
    const float3 v = to_eye / sqrt(dot(to_eye, to_eye));
    const float3 n = i.normal * rsqrt(dot(i.normal, i.normal));
    const float4 a = bp_tex(p, 0u, i.uv);
    const float4 b = bp_tex(p, 1u, i.uv);
    const float3 c = bp_tex(p, 2u, i.uv).rgb;
    const float one_minus_ndv = 1.0f - dot(v, n);
    const float scale = bp_matparam(p, 0u);
    const float intensity = bp_matparam(p, 8u);
    const float3 e0 = c * rim_tint0 * spb_unlit_rim2_rim(one_minus_ndv, 0.717999995f, 16.4080009f) + a.rgb * tint0;
    const float3 eb = b.rgb * b_tint * intensity;
    const float3 e1 = c * rim_tint1 * spb_unlit_rim2_rim(one_minus_ndv, 0.819999993f, 17.4650002f) + eb;
    const float w = saturate(i.blend.x) * saturate(bp_matparam(p, 4u) + 1.0f);
    const float alpha = (1.0f - w) * saturate(bpu_pow22(a.a)) + w * saturate(bpu_pow22(b.a));
    if (!(alpha > 9.99999975e-05f)) {
        discard;
    }
    return bpu_out(scale * e0 * (1.0f - w) + scale * e1 * w, alpha);
}
#endif

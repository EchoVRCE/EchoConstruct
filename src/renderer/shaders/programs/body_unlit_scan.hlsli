// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// Body 8edc17d2bf (G-LIT-MP-1T; ps_9B0B80A5ABBF7DA1_e000_06ea63e7fbff.ll:463-625): an unlit, translucent
// scrolling emissive. Included by its modules.
#ifndef SPB_UNLIT_SCAN
#define SPB_UNLIT_SCAN

// A distortion map at 5 uv bends uv by +-0.075. Layer A (that uv / 4, scrolling 0.03 t in v) and layer B
// (15 uv - t (0.1, 4.4e-9), sat(BLEND.x)-weighted) add, x COLOR.rgb; layer C (the bent uv with v x 6 + 0.15 t)
// adds under the rim clamp(|1.474 (1 - v.n)|^2.128). Alpha: COLOR.a x map alpha^2.2 x k_alpha^2.2 per layer, A plus
// BLEND.x B, faded by sat(BLEND.y) toward k_alpha^2.2; discard at <= 1e-4. BLEND.y also fades rgb toward
// pow(0, 2.2) = 0. k 0 distortion, 1 A, 2 B, 3 C; matparam dword 0 k_alpha, 1 layer0_emissive_intensity.
float4 spb_unlit_scan_rgb(VSOut i, MaterialPass p, float3 a_tint, float3 b_tint, float3 c_tint) {
    const float3 to_eye = camera_pos - i.world;
    const float3 v = to_eye / sqrt(dot(to_eye, to_eye));
    const float3 n = i.normal * rsqrt(dot(i.normal, i.normal));
    const float t = shader_time;
    const float2 d = bp_tex(p, 0u, i.uv * 5.0f).xy;
    const float2 uvd = float2(i.uv.x + -0.0748799816f + d.x * 0.149759963f, i.uv.y + -0.0748799816f + d.y * 0.149759963f);
    const float4 a = bp_tex(p, 1u, float2(uvd.x * 0.25f, t * 0.0299999993f + uvd.y * 0.25f));
    const float4 b = bp_tex(p, 2u, float2(i.uv.x * 15.0f - t * 0.100000001f, i.uv.y * 15.0f - t * 4.37113901e-09f));
    const float3 c = bp_tex(p, 3u, float2(uvd.x, t * 0.150000006f + uvd.y * 6.0f)).rgb;
    const float intensity = bp_matparam(p, 4u);
    const float3 ea = float3(a.r * a_tint.x * intensity, a.g * a_tint.y * intensity, a.b * a_tint.z * intensity);
    const float rim = min(max(exp2(log2(abs((1.0f - dot(v, n)) * 1.47399998f)) * 2.12800002f), 0.0f), 1.0f);
    const float k_alpha = bpu_pow22(bp_matparam(p, 0u));
    const float alpha_a = saturate(i.vtxalpha * bpu_pow22(a.a) * k_alpha);
    const float3 ec = c * c_tint * rim;
    const float alpha_b = saturate(i.vtxalpha * bpu_pow22(b.a) * k_alpha);
    const float bx = saturate(i.blend.x);
    const float3 eb = b.rgb * b_tint * bx;
    const float3 rgb = bp_emissive((eb + ea) * i.vtxcol) + ec;
    const float by = saturate(i.blend.y);
    const float alpha = (by * saturate(k_alpha) + (1.0f - by)) * (bx * alpha_b + alpha_a);
    if (alpha <= 9.99999975e-05f) discard;
    return bpu_out((by * bpu_pow22_zero() + (1.0f - by)) * rgb, alpha);
}

// Layer A untinted in red (8edc17d2bf); x * 1 is exact, so the product matches the stock.
float4 spb_unlit_scan(VSOut i, MaterialPass p, float2 a_tint_gb, float3 b_tint, float3 c_tint) {
    return spb_unlit_scan_rgb(i, p, float3(1.0f, a_tint_gb), b_tint, c_tint);
}
#endif

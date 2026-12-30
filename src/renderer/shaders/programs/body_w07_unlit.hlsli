// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// W07's unlit dynamic-mesh bodies, transcribed from their stock DXIL. Each returns SV_Target0; SV_Target1 is not
// modelled. Included by their modules.
#ifndef SPB_W07_UNLIT
#define SPB_W07_UNLIT

// Body ddabbd5abe (ps_1ACDA953365FEC8D_e000_ad2e1a571f4e.ll): one emissive map at (u / 2 - 4.4e-8 t, (v - t) / 2),
// rgb * k * layer0_emissive_intensity, alpha sat(a^2.2). No discard. k 0 = channel_emi.
float4 spb_w07_scroll_emissive(VSOut i, MaterialPass p, float3 k) {
    const float t = shader_time;
    const float4 e = bp_tex(p, 0u, float2(i.uv.x * 0.5f - t * 4.37113883e-08f, (i.uv.y - t) * 0.5f));
    return bpu_out(bp_emissive((e.rgb * k) * bp_matparam(p, 0u)), saturate(bpu_pow22(e.a)));
}

// Body 5ab03180d0 (ps_9FC718096DEF7851_e000_a2cb0777db29.ll): base_emi.rgb * k_base + rim_emi.rgb * k_rim, scaled by
// k_emissive_scale; alpha sat(base.a^2.2), discarded at <= 1e-4. k 0 = base_emi, 1 = rim_emi.
float4 spb_w07_two_emissive(VSOut i, MaterialPass p, float3 k_base, float3 k_rim) {
    const float4 base = bp_tex(p, 0u, i.uv);
    const float3 rim = bp_tex(p, 1u, i.uv).rgb;
    const float a = saturate(bpu_pow22(base.a));
    const float3 rgb = bp_matparam(p, 0u) * (rim * k_rim + base.rgb * k_base);
    if (!(a > 9.99999975e-05f)) discard;   // fcmp ugt: NaN keeps the pixel
    return bpu_out(bp_emissive(rgb), a);
}

// Body b66c22e34c (ps_462037305913D0A5_e000_5c7fdd7439d6.ll): an 8 x 8 flipbook at 3 frames/s, 63 frames played
// forward then back, the two neighbouring frames blended by frac(3t) and scrolled by (layer0_albedo_map_uoffset +
// 0.01 t, -4.4e-10 t); its alpha^2.2 fades out under BLEND.x and under BLEND.y x sat(100 noise + 0.368). The rgb is a
// constant tint x (1 - BLEND.x) x that fade; the alpha terms of the other two maps are x pow(0, 2.2) = 0, as in the
// stock. k 0 = flipbook (horizon_mp_wide), 1 = invisible_a_tile, 2 = scrolling noise.
float4 spb_w07_flipbook(VSOut i, MaterialPass p) {
    const float t = shader_time;
    const float frame = t * 3.0f;
    const float f0 = floor(frame);
    const float f1 = f0 + 1.0f;
    const float a0 = f0 % 63.0f;
    const float a1 = f1 % 63.0f;
    const float c0 = a0 + 0.00100000005f + (a0 * -0.0317460336f + 1.0f) * (f0 % 126.0f - a0);
    const float c1 = a1 + 0.00100000005f + (a1 * -0.0317460336f + 1.0f) * (f1 % 126.0f - a1);
    const float2 uv0 = float2((floor(c0 % 8.0f) + i.uv.x) * 0.125f, (floor(c0 * 0.125f) + i.uv.y) * 0.125f);
    const float2 uv1 = float2((floor(c1 % 8.0f) + i.uv.x) * 0.125f, (floor(c1 * 0.125f) + i.uv.y) * 0.125f);
    const float u_off = bp_matparam(p, 0u);
    const float2 scroll = float2(t * 0.00999999978f, t * 4.37113873e-10f);
    const float s0 = bp_tex(p, 0u, float2(u_off + uv0.x + scroll.x, uv0.y - scroll.y)).a;
    const float s1 = bp_tex(p, 0u, float2(u_off + uv1.x + scroll.x, uv1.y - scroll.y)).a;
    const float2 uv4 = i.uv * 0.25f;
    const float inv_a = bp_tex(p, 1u, i.uv).a;
    const float inv_a4 = bp_tex(p, 1u, uv4).a;
    const float noise = bp_tex(p, 2u, uv4).x;
    const float flip_a = saturate(bpu_pow22((s1 - s0) * frac(frame) + s0));
    const float zero = bpu_pow22_zero();
    const float inv_alpha = saturate(bpu_pow22(inv_a) * zero);
    const float inv_alpha4 = saturate(bpu_pow22(inv_a4) * zero);
    const float bx = saturate(i.blend.x);
    const float3 rgb0 = (1.0f - bx) * float3(0.000248924014f, 0.0763488933f, 0.109999999f);
    const float alpha0 = (1.0f - bx) * flip_a + bx * inv_alpha;
    const float m = saturate(i.blend.y) * saturate(noise * 100.0f + 0.368000001f);
    const float alpha = (1.0f - m) * alpha0 + m * inv_alpha4;
    if (!(alpha > 9.99999975e-05f)) discard;
    return bpu_out(bp_emissive(rgb0 * (1.0f - m)), alpha);
}

// Body 984fe2c243 (ps_CE624FC77C1C33F3_e000_a701cfce20e6.ll): a cover barrier's four emissive layers, each faded in
// and out by eye distance d and divided by the exposure:
//   0: base_emi.rgb x COLOR.rgb x tint0, d in (0.05, 2) fading out over 4..12 m; alpha COLOR.a x base.a^2.2 x tint0.a;
//   1: tint1 x sat(mask) x BLEND.x, fading in over 4..12 m and out over 40..100 m; no alpha;
//   2: detail_emi at the distorted uv / 2, scrolled (0.05 t, -2.2e-9 t), x intensity x tint2 x BLEND.y, d in
//      (0.05, 1) fading out over 15..50 m; alpha BLEND.y x detail.a^2.2 x tint2.a;
//   3: 0.4 tint3 x BLEND.z, d in (0.5, 2) fading out over 40..100 m; alpha BLEND.z x tint3.a.
// Layer 0 is weighted 0.2, layer 1 0.2. spb_w07_barrier_k takes layer 0's fade-out start and rate, its weight,
// layer 2's fade-out start and rate and layer 3's scale (c4d9d03ba9d8's differ). Tints are pow(sat(c), 2.2). Discard at alpha <= 1e-4. k 0 = flw (the distortion,
// at uv / 2, +-0.287), 1 = detail_emi, 2 = base_emi, 3 = blend_msk. matparam dwords: 4 layer2_emissive_intensity,
// 8-11 tint3, 12-15 tint2, 16-18 tint1, 20-23 tint0.
float4 spb_w07_barrier_k(VSOut i, MaterialPass p, float fade0_out, float fade0_rate, float w0, float fade2_out,
                         float fade2_rate, float k3) {
    const float3 to_eye = camera_pos - i.world;
    const float d = sqrt(dot(to_eye, to_eye));
    const float t = shader_time;
    const float2 dd = bp_tex(p, 0u, i.uv * 0.5f).xy;
    const float2 uvd = float2(i.uv.x + -0.286739975f + dd.x * 0.57347995f, i.uv.y + -0.286739975f + dd.y * 0.57347995f);
    const float4 base = bp_tex(p, 2u, i.uv);
    const float4 det = bp_tex(p, 1u, float2(t * 0.0500000007f + uvd.x * 0.5f, uvd.y * 0.5f - t * 2.1855695e-09f));
    const float msk = bp_tex(p, 3u, i.uv).x;
    const float inv = bp_inv_exposure();
    const float3 tint0 = bpl_pow22(float3(bp_matparam(p, 80u), bp_matparam(p, 84u), bp_matparam(p, 88u)));
    const float3 tint1 = bpl_pow22(float3(bp_matparam(p, 64u), bp_matparam(p, 68u), bp_matparam(p, 72u)));
    const float3 tint2 = bpl_pow22(float3(bp_matparam(p, 48u), bp_matparam(p, 52u), bp_matparam(p, 56u)));
    const float3 tint3 = bpl_pow22(float3(bp_matparam(p, 32u), bp_matparam(p, 36u), bp_matparam(p, 40u)));
    const float near4 = saturate((d - 4.0f) * 0.125f);
    const float far40 = 1.0f - saturate((d - 40.0f) * 0.0166666675f);
    const float fade0 = (1.0f - saturate((d - fade0_out) * fade0_rate)) * saturate((d - 0.0500000007f) * 0.512820482f);
    const float fade1 = far40 * near4;
    const float fade2 = (1.0f - saturate((d - fade2_out) * fade2_rate)) * saturate((d - 0.0500000007f) * 1.05263162f);
    const float fade3 = far40 * saturate((d - 0.5f) * 0.666666687f);
    const float alpha0 = saturate(i.vtxalpha * bpu_pow22(base.a) * bpu_pow22(bp_matparam(p, 92u)));
    const float3 e0 = base.rgb * i.vtxcol * tint0 * fade0;
    const float3 e1 = fade1 * tint1 * (saturate(i.blend.x) * saturate(msk));
    const float by = saturate(i.blend.y);
    const float3 e2 = bp_matparam(p, 16u) * det.rgb * tint2 * fade2 * by;
    const float alpha2 = saturate(bpu_pow22(det.a) * bpu_pow22(bp_matparam(p, 60u)));
    const float bz = saturate(i.blend.z);
    const float3 e3 = tint3 * k3 * fade3 * bz;
    const float alpha = by * alpha2 + alpha0 + bz * saturate(bpu_pow22(bp_matparam(p, 44u)));
    if (!(alpha > 9.99999975e-05f)) discard;
    return bpu_out(bp_emissive((e3 + e2 + e1 * 0.200000003f + e0 * w0) * inv), alpha);
}
float4 spb_w07_barrier(VSOut i, MaterialPass p) {
    return spb_w07_barrier_k(i, p, 4.0f, 0.125f, 0.200000003f, 15.0f, 0.0285714287f, 0.400000006f);
}

#endif

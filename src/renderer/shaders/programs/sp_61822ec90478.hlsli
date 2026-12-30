// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=61822ec90478 fn=sp_61822ec90478
// @slots 18,16,20,21,15,19
// @param 0 0 layer1_rim_intensity
// @param 1 0 k_alpha
// @param 2 0 layer2_alpha_map_voffset
// @param 3 0 layer1_emissive_intensity
// @param 4 0 layer3_blend_mask_offset
// @param 5 0 layer1_blend_mask_voffset
// @oracle set=F2BDB78051670BE5 element=0 model=unlit live=1
// The payload's holo layers (ps_F2BDB78051670BE5_e000_61822ec90478.ll:213-480). Three weights: w0 = sat(BLEND.x) x
// sat(blur(u, v + layer1 voffset).r), w1 = sat(BLEND.y) x sat(uv snap), w2 = sat((BLEND.z - sat(layer3 offset + noise))
// x 100). Each in turn lerps the tangent-frame normal (normal map under w0) toward (0, 0, 1); the result feeds the view
// rim |1 - (1 - v.n) x rim intensity|^2.556. rgb lerps from 1 to streak x tint x rim + the emissive tint (w0), to a
// constant cyan (w1), to 1 (w2); alpha from 0 to sat(k_alpha^2.2) x rim, to sat(square(u, v + layer2 voffset) x
// k_alpha^2.2), to 0. k 0 = veh_payload_a_nml, 1 = fx_cmn_shape_square_half_blur_clr, 2 = gfx_veh_payload_a_uv_snap_msk,
// 3 = fx_itt_holotable_noise_a_01_msk, 4 = fx_stn_040_arrival_anomaly_streak_a_01_msk, 5 = fx_cmn_shape_square_half_clr.
float4 sp_61822ec90478(VSOut i, MaterialPass p) {
    const float rim_intensity = bp_matparam(p, 0u);
    const float ka = bpu_pow22(bp_matparam(p, 4u));
    const float layer2_voffset = bp_matparam(p, 8u);
    const float emissive_intensity = bp_matparam(p, 12u);
    const float layer3_offset = bp_matparam(p, 16u);
    const float layer1_voffset = bp_matparam(p, 20u);

    const float2 nm = bp_tex(p, 0u, i.uv).rg * 2.0f - 1.0f;
    const float w0 = saturate(i.blend.x) * saturate(bp_tex(p, 1u, float2(i.uv.x, i.uv.y + layer1_voffset)).r);
    const float w1 = saturate(i.blend.y) * saturate(bp_tex(p, 2u, i.uv).r);
    const float w2 = saturate((i.blend.z - saturate(layer3_offset + bp_tex(p, 3u, i.uv).r)) * 100.0f);

    float3 tn = float3(w0 * nm.x, w0 * nm.y, (1.0f - w0) + w0 * sqrt(saturate((1.0f - nm.y * nm.y) - nm.x * nm.x)));
    tn = float3(tn.xy * (1.0f - w1), (1.0f - w1) * tn.z + w1);
    tn = float3(tn.xy * (1.0f - w2), tn.z * (1.0f - w2) + w2);
    const float3 n = rsqrt(dot(i.normal, i.normal)) * i.normal;
    const float3 t = rsqrt(dot(i.tangent.xyz, i.tangent.xyz)) * i.tangent.xyz;
    const float3 b = cross(n, t) * i.tangent.w;
    const float3 nt = (tn.x * t + tn.y * b) + tn.z * n;
    const float3 nw = rsqrt(dot(nt, nt)) * nt;

    const float3 d = camera_pos - i.world;
    const float3 v = d / sqrt(dot(d, d));
    const float rim = min(max(exp2(log2(abs(1.0f - (1.0f - dot(v, nw)) * rim_intensity)) * 2.55599999f), 0.0f), 1.0f);
    const float3 streak = bp_tex(p, 4u, i.uv).rgb;
    const float square = bp_tex(p, 5u, float2(i.uv.x, i.uv.y + layer2_voffset)).r;
    const float zero_layer = saturate(bpu_pow22_zero() * ka);

    const float3 glow = float3(streak.r * 0.0289911907f * rim, streak.g * 0.358653933f * rim, rim * streak.b) +
                        emissive_intensity * float3(0.0143105108f, 0.190462634f, 0.50543195f);
    float3 rgb = (1.0f - w0) + w0 * glow;
    float a = (1.0f - w0) * zero_layer + saturate(ka) * rim * w0;
    rgb = (1.0f - w1) * rgb + w1 * float3(0.0120811295f, 1.34609771f, 2.0f);
    a = (1.0f - w1) * a + w1 * saturate(square * ka);
    a = a * (1.0f - w2) + w2 * zero_layer;
    if (a <= 9.99999975e-05f) discard;   // fcmp ugt: NaN keeps the pixel
    return bpu_out(rgb * (1.0f - w2) + w2, a);
}

// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// The unlit rim-lit emissive bodies (e992ce157c, 112a37bd12): included by their modules, defined once.
#ifndef SPB_UNLIT_RIM
#define SPB_UNLIT_RIM

// clamp(|1 - (1 - dot(v, n)) * scale| ^ power, 0, 1), v = to the eye, n = NORMALWS normalized.
float spb_rim(VSOut i, float scale, float power) {
    const float3 d = camera_pos - i.world;
    const float3 v = d / sqrt(dot(d, d));
    const float3 n = rsqrt(dot(i.normal, i.normal)) * i.normal;
    return min(max(exp2(log2(abs(1.0f - (1.0f - dot(v, n)) * scale)) * power), 0.0f), 1.0f);
}

// One layer: two taps of map k at uv, rgb = tap.rgb * k0 + tap.rgb * k1 * rim, alpha = sat(tap.a ^ 2.2).
float4 spb_rim_layer(VSOut i, MaterialPass p, uint k, float3 k0, float3 k1, float rim) {
    const float4 e0 = bp_tex(p, k, i.uv);
    const float3 e1 = bp_tex(p, k, i.uv).rgb;
    return float4((e1 * k1) * rim + bp_emissive(e0.rgb * k0), saturate(bpu_pow22(e0.a)));
}

// ps_38FD1024DE5E90DD_e000_98dcff25e100.ll:188-285. k 0 = the emissive map.
float4 spb_rim_emissive(VSOut i, MaterialPass p, float3 k0, float3 k1, float rim_scale, float rim_power) {
    const float4 c = spb_rim_layer(i, p, 0u, k0, k1, spb_rim(i, rim_scale, rim_power));
    if (c.a <= 9.99999975e-05f) discard;   // fcmp ugt: NaN keeps the pixel
    return bpu_out(c.rgb, c.a);
}

// ps_139D336DE8890D15_e000_7936e0ce4c09.ll:204-458. Four rim layers blended in turn by BLEND.xyz, each weight
// times sat(matparamcb layerN_blend_mask_offset + 1). Layer 0 has its own rim; layers 1-3 share the second.
// k 0..3 = layer 0..3's map. kN = (base, rim) constants of layer N.
float4 spb_rim_layers4(VSOut i, MaterialPass p, float3 k0[4], float3 k1[4], float2 rim0, float2 rim1) {
    const float r0 = spb_rim(i, rim0.x, rim0.y);
    const float r1 = spb_rim(i, rim1.x, rim1.y);
    float4 c = spb_rim_layer(i, p, 0u, k0[0], k1[0], r0);
    [unroll] for (uint l = 1u; l < 4u; ++l) {
        const float4 layer = spb_rim_layer(i, p, l, k0[l], k1[l], r1);
        const float w = saturate(i.blend[l - 1u]) * saturate(bp_matparam(p, (l - 1u) * 4u) + 1.0f);
        c = (1.0f - w) * c + w * layer;
    }
    if (c.a <= 9.99999975e-05f) discard;
    return bpu_out(c.rgb, c.a);
}

#endif

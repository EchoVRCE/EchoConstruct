// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=d19a1638f19e fn=sp_d19a1638f19e
// @slots 15,16,17,18,19
// @param 0 0 k_emissive_scale
// @param 1 0 layer2_lighting_blend_alpha
// @param 2 0 layer1_blend_mask_offset
// @param 3 0 layer2_emissive_intensity
// @param 4 0 layer2_rim_tint_color
// @param 5 1 layer2_rim_tint_color
// @param 6 2 layer2_rim_tint_color
// @param 8 0 layer2_emissive_tint_color
// @param 9 1 layer2_emissive_tint_color
// @param 10 2 layer2_emissive_tint_color
// @param 12 0 layer1_emissive_intensity
// @oracle set=C28A008119DE37B3 element=0 model=unlit live=1
// The remote detonator (ps_C28A008119DE37B3_e000_d19a1638f19e.ll:208-477): with r = 1 - v.n, layer 0 = held base x k plus
// held rim x k x |1 - 0.718 r|^16.408, layer 1 = deployed x k x intensity 1 plus held rim x k x |1 - 0.82 r|^17.465,
// layer 2 = active x (intensity 2 x sat(emissive tint)^2.2 + 15 sat(rim tint)^2.2 x r^5.072), each x
// k_emissive_scale. Layer 1 over 0 by w1 = sat(BLEND.x) sat(offset 1 + 1), layer 2 over that by
// w2 = sat(4 blend.r) x layer2_lighting_blend_alpha x sat(BLEND.y). alpha = layer 0/1's sat(map.a^2.2) mixed by w1.
// k 0 = held rim, k 1 = deployed, k 2 = held base, k 3 = active, k 4 = active blend.
float sp_d19a1638f19e_rim(float x, float power) { return saturate(exp2(log2(abs(x)) * power)); }

float4 sp_d19a1638f19e(VSOut i, MaterialPass p) {
    const float3 d = camera_pos - i.world;
    const float3 v = d / sqrt((d.x * d.x + d.y * d.y) + d.z * d.z);
    const float3 n = i.normal * rsqrt(dot(i.normal, i.normal));
    const float r = 1.0f - dot(v, n);
    const float3 rim = bp_tex(p, 0u, i.uv).rgb;
    const float4 deployed = bp_tex(p, 1u, i.uv);
    const float4 base = bp_tex(p, 2u, i.uv);
    const float3 active = bp_tex(p, 3u, i.uv).rgb;
    const float blend = bp_tex(p, 4u, i.uv).r;
    const float scale = bp_matparam(p, 0u);
    const float3 rim_tint = float3(bpu_pow22(bp_matparam(p, 16u)), bpu_pow22(bp_matparam(p, 20u)), bpu_pow22(bp_matparam(p, 24u)));
    const float3 emissive_tint = float3(bpu_pow22(bp_matparam(p, 32u)), bpu_pow22(bp_matparam(p, 36u)), bpu_pow22(bp_matparam(p, 40u)));
    const float3 c0 = (rim * float3(15.1062651f, 50.0f, 39.4656677f) * sp_d19a1638f19e_rim(1.0f - r * 0.717999995f, 16.4080009f)
                       + base.rgb * float3(3.02125311f, 10.0f, 7.89313316f)) * scale;
    const float3 c1 = (rim * float3(13.5636139f, 44.8940010f, 35.4354324f) * sp_d19a1638f19e_rim(1.0f - r * 0.819999993f, 17.4650002f)
                       + deployed.rgb * float3(0.302125305f, 1.0f, 0.789313316f) * bp_matparam(p, 48u)) * scale;
    const float3 c2 = (active * 15.0f * rim_tint * sp_d19a1638f19e_rim(r, 5.07200003f)
                       + bp_matparam(p, 12u) * active * emissive_tint) * scale;
    const float w1 = saturate(i.blend.x) * saturate(bp_matparam(p, 8u) + 1.0f);
    const float w2 = saturate(blend * 4.0f) * bp_matparam(p, 4u) * saturate(i.blend.y);
    const float a = (1.0f - w1) * saturate(bpu_pow22(base.a)) + w1 * saturate(bpu_pow22(deployed.a));
    if (a <= 9.99999975e-05f) discard;   // fcmp ugt: NaN keeps the pixel
    return bpu_out((1.0f - w2) * (c0 * (1.0f - w1) + c1 * w1) + c2 * w2, a);
}

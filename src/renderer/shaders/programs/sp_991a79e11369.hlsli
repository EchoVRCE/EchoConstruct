// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=991a79e11369 fn=sp_991a79e11369
// @slots 15,16,17,18
// @param 0 0 layer0_rim_tint_color
// @param 1 1 layer0_rim_tint_color
// @param 2 2 layer0_rim_tint_color
// @param 4 0 layer2_emissive_intensity
// @param 8 0 layer3_emissive_tint_color
// @param 9 1 layer3_emissive_tint_color
// @param 10 2 layer3_emissive_tint_color
// @param 11 3 layer3_emissive_tint_color
// @param 12 0 layer2_emissive_tint_color
// @param 13 1 layer2_emissive_tint_color
// @param 14 2 layer2_emissive_tint_color
// @param 15 3 layer2_emissive_tint_color
// @param 16 0 layer1_emissive_tint_color
// @param 17 1 layer1_emissive_tint_color
// @param 18 2 layer1_emissive_tint_color
// @param 20 0 layer0_emissive_tint_color
// @param 21 1 layer0_emissive_tint_color
// @param 22 2 layer0_emissive_tint_color
// @param 23 3 layer0_emissive_tint_color
// @oracle set=E7C48A00889D26ED element=0 model=unlit live=1
// ps_E7C48A00889D26ED_e000_991a79e11369.ll:432-747, four unlit emissive layers. k 0 = flow map (uv / 2), k 1 = the
// layer-2 map at the flow-distorted uv / 2 scrolled by (0.1 t, -4.37e-9 t), k 2 = the base map, k 3 = layer 1's mask.
// Layer 0: COLOR x 0.15 x base x tint0; its rim, base x rim_tint x clamp(|1 - v.n|^0.711) faded out over 15-20 m, is
// added after the exposure divide. Layer 1: tint1 / 2 x sat(mask.x) x sat(BLEND.x); layer 2: intensity x map x tint2 x
// sat(BLEND.y); layer 3: tint3 x 0.4 x sat(BLEND.z). Tints are pow(sat(c), 2.2). Alpha = sat(COLOR.a base.a^2.2
// tint0.a^2.2) + sat(BLEND.y) sat(map.a^2.2 tint2.a^2.2) + sat(BLEND.z) sat(tint3.a^2.2); discard at <= 1e-4.
float3 sp_991a_pow22(float r, float g, float b) { return float3(bpu_pow22(r), bpu_pow22(g), bpu_pow22(b)); }

float4 sp_991a79e11369(VSOut i, MaterialPass p) {
    const float3 to_eye = camera_pos - i.world;
    const float d = sqrt(dot(to_eye, to_eye));
    const float3 v = to_eye / d;
    const float3 n = i.normal * rsqrt(dot(i.normal, i.normal));
    const float2 flow = bp_tex(p, 0u, i.uv * 0.5f).xy;
    const float2 duv = i.uv + -0.286739975f + flow * 0.57347995f;
    const float t = shader_time;
    const float4 map2 = bp_tex(p, 1u, float2(duv.x * 0.5f + t * 0.100000001f, duv.y * 0.5f - t * 4.37113901e-09f));
    const float4 base = bp_tex(p, 2u, i.uv);
    const float mask = bp_tex(p, 3u, i.uv).x;

    const float3 tint0 = sp_991a_pow22(bp_matparam(p, 80u), bp_matparam(p, 84u), bp_matparam(p, 88u));
    const float3 rim_tint = sp_991a_pow22(bp_matparam(p, 0u), bp_matparam(p, 4u), bp_matparam(p, 8u));
    const float3 tint1 = sp_991a_pow22(bp_matparam(p, 64u), bp_matparam(p, 68u), bp_matparam(p, 72u));
    const float3 tint2 = sp_991a_pow22(bp_matparam(p, 48u), bp_matparam(p, 52u), bp_matparam(p, 56u));
    const float3 tint3 = sp_991a_pow22(bp_matparam(p, 32u), bp_matparam(p, 36u), bp_matparam(p, 40u));
    const float intensity2 = bp_matparam(p, 16u);

    const float3 e0 = i.vtxcol * 0.150000006f * base.rgb * tint0;
    const float rim = min(max(exp2(log2(abs(1.0f - dot(v, n))) * 0.711000025f), 0.0f), 1.0f);
    const float3 rim_rgb = rim_tint * base.rgb * ((1.0f - saturate((d - 15.0f) * 0.200000003f)) * rim);
    const float a0 = saturate(i.vtxalpha * bpu_pow22(base.a) * bpu_pow22(bp_matparam(p, 92u)));

    const float w1 = saturate(i.blend.x) * saturate(mask);
    const float3 e1 = tint1 * 0.5f * w1;
    const float w2 = saturate(i.blend.y);
    const float3 e2 = intensity2 * map2.rgb * tint2 * w2;
    const float a2 = saturate(bpu_pow22(map2.a) * bpu_pow22(bp_matparam(p, 60u)));
    const float w3 = saturate(i.blend.z);
    const float3 e3 = tint3 * 0.400000006f * w3;
    const float a3 = saturate(bpu_pow22(bp_matparam(p, 44u)));

    const float alpha = w2 * a2 + a0 + w3 * a3;
    if (!(alpha > 9.99999975e-05f)) {
        discard;
    }
    return bpu_out(bp_emissive((e2 + e0 + e1 + e3) * bp_inv_exposure() + rim_rgb), alpha);
}

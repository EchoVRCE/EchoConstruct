// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// The unlit rim glows of dyson's dome: blend 12 with SV_Target1 = 1, so they add to what is behind. Included by
// their modules. Matparams are baked into the code; none are read.
#ifndef SPB_RIM_GLOW
#define SPB_RIM_GLOW

// pow(|(1 - v.n) x scale|, power), at least 0; v the unit vector to the eye.
float spb_rim_fresnel(VSOut i, float3 v, float scale, float power) {
    const float3 n = i.normal * rsqrt(dot(i.normal, i.normal));
    return max(exp2(log2(abs((1.0f - dot(v, n)) * scale)) * power), 0.0f);
}

// Body of 86fd7580dfa4 (ps_0DAD304DC3410F53_e000_86fd7580dfa4.ll:448-505), no maps: rim = fresnel(0.105, 1.468)
// faded in over 0.6-1.2 m, glow = the exposure-divided base faded in alike and out from far_start at far_rate per m.
// rgb = (rim x (0, 6.718, 9.181) + glow x (0, 1.229, 1.836)) x COLOR.rgb, a = sat(COLOR.a). The stock's red terms are
// x pow(0, 2.2) = 0. fade_rim: d252214fd7c2 fades the rim out too.
float4 spb_rim_glow_vtx(VSOut i, float far_start, float far_rate, bool fade_rim, float3 rim_k, float3 glow_k) {
    const float3 to_eye = camera_pos - i.world;
    const float d = sqrt(dot(to_eye, to_eye));
    const float near = saturate((d - 0.600000024f) * 1.66666663f);
    const float far = 1.0f - saturate((d - far_start) * far_rate);
    float rim = near * min(spb_rim_fresnel(i, to_eye / d, 0.104999997f, 1.46800005f), 1.0f);
    if (fade_rim) rim *= far;
    const float3 glow = bp_inv_exposure() * glow_k * (far * near);
    return bpl_out((rim * rim_k + glow) * i.vtxcol, saturate(i.vtxalpha));
}

// Body of 1735042013f3 (ps_13624CD1076EEBC3_e000_1735042013f3.ll:468-545): rim = fresnel(0.456, 1.357) faded in over
// 1-4 m, x COLOR.rgb x (1.551, 0.4725, 0.7173); plus the exposure-divided orange (1.700, 0.1483, 0.3826) faded in alike,
// x mask = sat(BLEND.x - sat(k 1 .x)). a = mask + sat(COLOR.a pow(k 0 .a, 2.2)). fade_far: 37be60a3c149 also fades the
// rim and the orange out over 4-16 m. k 0 = the alpha map (UV1.xy), k 1 = the mask (UV1.zw: TEXCOORD1, i.uv in the preview).
float4 spb_rim_glow_masked(VSOut i, MaterialPass p, bool fade_far) {
    const float3 to_eye = camera_pos - i.world;
    const float d = sqrt(dot(to_eye, to_eye));
    const float near = saturate((d - 1.0f) * 0.333333343f);
    const float far = fade_far ? 1.0f - saturate((d - 4.0f) * 0.0833333358f) : 1.0f;
    const float rim = near * min(spb_rim_fresnel(i, to_eye / d, 0.456f, 1.35699999f), 1.0f) * far;
    const float fade = far * near;
    const float mask = saturate(i.blend.x - saturate(bp_tex(p, 1u, i.uv).x));
    const float3 orange = bp_inv_exposure() * float3(1.70042896f, 0.148300424f, 0.382589579f) * fade * mask;
    const float3 rgb = orange + i.vtxcol * float3(1.5508889f, 0.472509384f, 0.717320263f) * rim;
    return bpl_out(rgb, mask + saturate(i.vtxalpha * bpl_pow22(bp_tex(p, 0u, i.uv).a)));
}

// Layer 0: k 4 x COLOR x base_k, faded in over 1-4 m, lerped by sat(BLEND.x) toward k 3 x 50 and min'd with itself.
// Layer 1, x sat(BLEND.y): two k 0 taps scrolled over the k 2 flow-distorted uv x the exposure-divided glow_k on a
// fresnel(0.64, 2.759) rim faded in over 0.3-3 m, plus k 1 x COLOR x scan_k faded in over 1-2 m. fade_far also fades
// layer 0 and the rim out over 4-16 m and the scan over 4-20 m.
float4 spb_rim_glow_flow(VSOut i, MaterialPass p, float3 base_k, float3 scan_k, float3 glow_k, bool fade_far) {
    const float3 to_eye = camera_pos - i.world;
    const float d = sqrt(dot(to_eye, to_eye));
    const float t = shader_time;
    const float2 uvd = i.uv * 2.0f;
    const float2 du = uvd + -0.150000006f + bp_tex(p, 2u, uvd).xy * 0.300000012f;
    const float4 base = bp_tex(p, 4u, i.uv);
    const float4 alt = bp_tex(p, 3u, i.uv);
    const float4 scan = bp_tex(p, 1u, float2(du.x, du.y + t * 0.0799999982f));
    const float3 glow_a = bp_tex(p, 0u, float2(du.x, du.y + t * 0.0500000007f)).rgb;
    const float3 glow_b = bp_tex(p, 0u, float2(du.x * 0.25f + t * 0.000314146309f, du.y * 0.25f + t * 0.0199975315f)).rgb;

    const float near = saturate((d - 1.0f) * 0.333333343f);
    const float far = fade_far ? 1.0f - saturate((d - 4.0f) * 0.0833333358f) : 1.0f;
    const float base_fade = fade_far ? far * near : near;
    const float scan_fade = fade_far ? (1.0f - saturate((d - 4.0f) * 0.0625f)) * saturate(d - 1.0f) : saturate(d - 1.0f);
    const float4 l0 = float4(i.vtxcol * base_k * base.rgb * base_fade, saturate(i.vtxalpha * bpl_pow22(base.a)));
    const float4 target = float4(alt.rgb * 50.0f, saturate(bpl_pow22(alt.a)));
    const float4 layer0 = min(l0, saturate(i.blend.x) * (target - l0) + l0);

    float rim = saturate((d - 0.300000012f) * 0.370370358f) * min(spb_rim_fresnel(i, to_eye / d, 0.639999986f, 2.75900006f), 1.0f);
    if (fade_far) rim *= far;
    const float3 l1 = glow_a * glow_k * glow_b * bp_inv_exposure() * rim + i.vtxcol * scan_k * scan.rgb * scan_fade;
    const float by = saturate(i.blend.y);
    return bpl_out(by * l1 + layer0.rgb, by * saturate(i.vtxalpha * bpl_pow22(scan.a)) + layer0.a);
}

// Layer 0 of 000593da3cb1: COLOR x glow_k x k 0, exposure-divided, faded in over 0.35-0.65 m and out over 25-75 m,
// plus a fresnel(0.18, 1.5) rim x rim_k faded in over 0.3-0.65 m and out over 10-25 m; a = sat(COLOR.a pow(k 0 .a, 2.2)).
float4 spb_rim_glow_layer0(VSOut i, MaterialPass p, float d, float3 v, float inv, float3 glow_k, float3 rim_k) {
    const float4 base = bp_tex(p, 0u, i.uv);
    const float fade0 = (1.0f - saturate((d - 25.0f) * 0.019999999552965164f)) * saturate((d - 0.3499999940395355f) * 3.3333334922790527f);
    const float3 glow = i.vtxcol * glow_k * base.rgb * inv * fade0;
    const float rim = saturate((d - 0.30000001192092896f) * 2.8571431636810303f)
                      * min(spb_rim_fresnel(i, v, 0.18000000715255737f, 1.5f), 1.0f)
                      * (1.0f - saturate((d - 10.0f) * 0.06666667014360428f));
    return float4(rim * rim_k + glow, saturate(i.vtxalpha * bpl_pow22(base.a)));
}

// Body of 32a6748f4996 (ps_769197C789FD8E59_e000_32a6748f4996.ll): layer 0 alone, with the perframe fog.
float4 spb_rim_glow_single(VSOut i, MaterialPass p, float3 glow_k, float3 rim_k) {
    const float3 to_eye = camera_pos - i.world;
    const float d = sqrt(dot(to_eye, to_eye));
    const float4 layer0 = spb_rim_glow_layer0(i, p, d, to_eye / d, bp_inv_exposure(), glow_k, rim_k);
    return bpl_out(bpl_perframe_fog(layer0.rgb, d, i.world.y), layer0.a);
}

// Body of 60f385f26f55 (ps_0161DAA5FCBF9F7D_e000_60f385f26f55.ll:417-602): one map (k 0) scrolled to
// (u - t, 4 v - t x 4.37e-8). rgb = map x glow_k faded out over 8-15 m, plus map x rim_k x a fresnel(0.312, 1.468) rim
// faded out over 4-8 m; no vertex colour, no exposure. a = sat(pow(k 0 .a, 2.2)). Then the perframe fog.
float4 spb_scroll_rim_glow(VSOut i, MaterialPass p, float3 glow_k, float3 rim_k) {
    const float3 to_eye = camera_pos - i.world;
    const float d = sqrt(dot(to_eye, to_eye));
    const float2 uv = float2(i.uv.x - shader_time, i.uv.y * 4.0f - shader_time * 4.37113883e-08f);
    const float4 tex = bp_tex(p, 0u, uv);
    const float3 glow = tex.rgb * glow_k * (1.0f - saturate((d - 8.0f) * 0.142857149f));
    const float rim = min(spb_rim_fresnel(i, to_eye / d, 0.312000006f, 1.46800005f), 1.0f)
                      * (1.0f - saturate((d - 4.0f) * 0.25f));
    return bpl_out(bpl_perframe_fog(tex.rgb * rim_k * rim + glow, d, i.world.y), saturate(bpl_pow22(tex.a)));
}

// Body of 000593da3cb1 (ps_F5421225629A0D1F_e000_000593da3cb1.ll:413-670), combustion's outside glow. Layer 0: COLOR x
// glow_k x k 0, exposure-divided, faded in over 0.35-0.65 m and out over 25-75 m, plus a fresnel(0.18, 1.5) rim x rim_k
// faded in over 0.3-0.65 m and out over 10-25 m; a = sat(COLOR.a pow(k 0 .a, 2.2)). Layer 1: k 2 x (1.700, 0.1068,
// 0.2816), exposure-divided, faded in over 0.6-1.2 m; a = sat(pow(k 2 .a, 2.2)). Without k 2 (5fe4eb18f01e) both are
// 1. The layers mix by m = sat(BLEND.x - sat(k 1 .x + mask_bias)), then take the perframe fog. k 0 at UV1.xy; k 1,
// k 2 at UV1.zw (i.uv here).
float4 spb_rim_glow_layered(VSOut i, MaterialPass p, float3 glow_k, float3 rim_k, bool layer1_map, float mask_bias) {
    const float3 to_eye = camera_pos - i.world;
    const float d = sqrt(dot(to_eye, to_eye));
    const float inv = bp_inv_exposure();
    const float4 layer0 = spb_rim_glow_layer0(i, p, d, to_eye / d, inv, glow_k, rim_k);

    const float4 tex1 = layer1_map ? bp_tex(p, 2u, i.uv) : float4(1.0f, 1.0f, 1.0f, 1.0f);
    const float fade1 = saturate((d - 0.6000000238418579f) * 1.6666666269302368f);
    const float3 layer1 = tex1.rgb * float3(1.7004289627075195f, 0.10684329271316528f, 0.28162676095962524f) * inv * fade1;
    const float alpha1 = layer1_map ? saturate(bpl_pow22(tex1.a)) : 1.0f;

    const float m = saturate(i.blend.x - saturate(bp_tex(p, 1u, i.uv).x + mask_bias));
    return bpl_out(bpl_perframe_fog((1.0f - m) * layer0.rgb + layer1 * m, d, i.world.y), (1.0f - m) * layer0.a + m * alpha1);
}

#endif

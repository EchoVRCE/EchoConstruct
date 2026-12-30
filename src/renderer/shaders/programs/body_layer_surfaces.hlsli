// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// Layered surface builders shared by the lightmapped and the volume-lit bodies: they read only material maps,
// the vertex frame and bpl_* helpers, so any oracle model can include them.
#ifndef SPB_LAYER_SURFACES
#define SPB_LAYER_SURFACES

float3 spl3_ts_to_world(BplFrame f, float3 ts) {
    const float3 n = ts.y * f.b + ts.z * f.n0 + ts.x * f.t;
    return n * rsqrt(dot(n, n));
}

// spb_lm_static_blend2_raised's surface (body_lm_static_layers.hlsli): two composite layers, k 0-3 and 5-8, the wave at 4,
// the mask at 9.
BplSurface spb_blend2_surface(VSOut i, MaterialPass p, BplFrame f, float2 mask_scale, float raise, float gain) {
    const float2 wave = bp_tex(p, 4u, i.uv * 0.5f).rg;
    const float3 n0 = bpl_detail_ts(bp_tex(p, 3u, i.uv).rg, wave);
    const float3 n1 = bpl_detail_ts(bp_tex(p, 8u, i.uv).rg, wave);
    const float w = saturate((i.blend.x - saturate(bp_tex(p, 9u, i.uv * mask_scale).x + raise)) * gain);
    const float3 r = (1.0f - w) * n0 + n1 * w;
    const float3 nw = r.x * f.t + r.y * f.b + r.z * f.n0;
    BplSurface s = bpl_composite_surface(i, p, nw * rsqrt(dot(nw, nw)));
    const float4 spec1 = bp_tex(p, 6u, i.uv);
    const float4 comp1 = bp_tex(p, 7u, i.uv);
    s.albedo = (1.0f - w) * s.albedo + w * bp_tex(p, 5u, i.uv).rgb;
    s.spec = s.spec * (1.0f - w) + spec1.rgb * spec1.a * w;
    s.spec_a = (1.0f - w) * s.spec_a + w * spec1.a;
    s.rough = (1.0f - w) * s.rough + w * comp1.x;
    s.cavity = (1.0f - w) * s.cavity + w * comp1.y;
    s.metal_keep = (1.0f - w) * s.metal_keep + w * saturate(1.0f - comp1.z);
    return s;
}

// ps_8095870ED4DA2159_e000_6d87353874b6.ll:826-1072, blend2's glow permutation: layer 0's normal takes the wave map at
// uv and strength 0.03, layer 1's takes its own detail map (k 8, uv / 2) at full strength; the mask (k 9) is at
// uv / 2, raised 0.31, gain 100. Layer 1 brings only albedo (less 0.03 x a detail albedo map, k 10 at uv / 2),
// cavity and metal_keep (k 6 = its components; it has no specular map). A glow map (k 11) scrolls at
// (u / 2 - t x 4.37e-8, (v - t) / 2), x glow_tint, faded out over 5-20 m and weighted by w, into `emissive`.
// k 0-3 = layer 0's diffuse, specular, components, normals; 4 = wave; 5 = layer 1's diffuse; 7 = its normals.
BplSurface spb_blend2_glow_surface(VSOut i, MaterialPass p, BplFrame f, float3 glow_tint, out float3 emissive) {
    const float2 half_uv = i.uv * 0.5f;
    const float3 n0 = bpl_detail_ts_k(bp_tex(p, 3u, i.uv).rg, bp_tex(p, 4u, i.uv).rg, 0.0299999993f);
    const float3 n1 = bpl_detail_ts_k(bp_tex(p, 7u, i.uv).rg, bp_tex(p, 8u, half_uv).rg, 1.0f);
    const float w = saturate((i.blend.x - saturate(bp_tex(p, 9u, half_uv).x + 0.310000002f)) * 100.0f);
    const float3 r = (1.0f - w) * n0 + n1 * w;
    const float3 nw = r.x * f.t + r.y * f.b + r.z * f.n0;
    BplSurface s = bpl_composite_surface(i, p, nw * rsqrt(dot(nw, nw)));
    const float4 comp1 = bp_tex(p, 6u, i.uv);
    s.albedo = (1.0f - w) * s.albedo + w * (bp_tex(p, 5u, i.uv).rgb - bp_tex(p, 10u, half_uv).rgb * 0.0299999993f);
    s.cavity = (1.0f - w) * s.cavity + w * comp1.y;
    s.metal_keep = (1.0f - w) * s.metal_keep + w * saturate(1.0f - comp1.z);
    const float2 glow_uv = float2(half_uv.x - shader_time * 4.37113883e-08f, (i.uv.y - shader_time) * 0.5f);
    const float fade = 1.0f - saturate((f.dist - 5.0f) * 0.0666666701f);
    emissive = bp_tex(p, 11u, glow_uv).rgb * glow_tint * fade * w;
    return s;
}

// ps_57E2EDE896F7CC83_e000_217413668764.ll:779-979. The composite surface (wave detail at uv / 2) under a paint
// layer weighted by BLEND.x against a mask (x 22.2): the paint's normal map, albedo 0.58 x tint x COLOR, a near-zero
// F0 and fixed rough / spec_a, with only 0.105 of the weight on albedo and F0; cavity and metal_keep go to 1.
// k 0-3 = composite diffuse, specular, components, normals; 4 = wave; 5 = paint tint; 6 = paint specular;
// 7 = paint mask; 8 = paint normals.
BplSurface spl3_paint_surface(VSOut i, MaterialPass p, BplFrame f) {
    const float w = saturate((i.blend.x - saturate(bp_tex(p, 7u, i.uv).r)) * 22.2222214f);
    const float3 ts = bpl_detail_ts(bp_tex(p, 3u, i.uv).rg, bp_tex(p, 4u, i.uv * 0.5f).rg);
    const float2 pn = bpl_unpack_xy(bp_tex(p, 8u, i.uv).rg);
    const float3 tint = bp_tex(p, 5u, i.uv).rgb * i.vtxcol;
    const float3 f0 = bp_tex(p, 6u, i.uv).rgb * float3(8.13736369e-06f, 7.99898226e-06f, 8.13736369e-06f);
    const float3 paint_spec = lerp(f0 * tint, f0, 0.119999997f);
    const float wa = w * 0.104999997f;
    const float4 spec = bp_tex(p, 1u, i.uv);
    const float4 comp = bp_tex(p, 2u, i.uv);
    BplSurface s;
    s.albedo = lerp(bp_tex(p, 0u, i.uv).rgb, tint * 0.581627309f, wa);
    s.spec = lerp(spec.rgb * spec.a, paint_spec, wa);
    s.spec_a = spec.a * (1.0f - wa) + w * 0.000860999979f;
    s.rough = comp.x * (1.0f - wa) + w * 0.100379996f;
    s.cavity = lerp(comp.y, 1.0f, w);
    s.metal_keep = lerp(saturate(1.0f - comp.z), 1.0f, w);
    s.n = spl3_ts_to_world(f, lerp(ts, float3(pn, bpl_unpack_z(pn)), w));
    return s;
}

// spl3_lm_static_blend3's surface (inputs_static.hlsli): blend2's two layers (mask at uv * mask_scale, raised, x gain)
// under a third normal at w2 = sat(BLEND.y - sat(mask2 * 0.75 + 0.32)), which also raises cavity and metal_keep to 1.
// k 0-3 = layer0 diffuse, specular, components, normals; 4 = wave; 5-8 = layer1's four; 9 = layer1 mask;
// 10 = layer2 mask; 11 = layer2 normals.
BplSurface spb_blend3_surface(VSOut i, MaterialPass p, BplFrame f, float2 mask_scale, float raise, float gain, out float w2) {
    const float2 wave = bp_tex(p, 4u, i.uv * 0.5f).rg;
    const float w1 = saturate((i.blend.x - saturate(bp_tex(p, 9u, i.uv * mask_scale).r + raise)) * gain);
    w2 = saturate(i.blend.y - saturate(bp_tex(p, 10u, i.uv).r * 0.75f + 0.319999993f));
    const float3 ts01 = lerp(bpl_detail_ts(bp_tex(p, 3u, i.uv).rg, wave), bpl_detail_ts(bp_tex(p, 8u, i.uv).rg, wave), w1);
    const float2 n2 = bpl_unpack_xy(bp_tex(p, 11u, i.uv).rg);
    const float4 spec0 = bp_tex(p, 1u, i.uv);
    const float4 spec1 = bp_tex(p, 6u, i.uv);
    const float4 comp0 = bp_tex(p, 2u, i.uv);
    const float4 comp1 = bp_tex(p, 7u, i.uv);
    BplSurface s;
    s.albedo = lerp(bp_tex(p, 0u, i.uv).rgb, bp_tex(p, 5u, i.uv).rgb, w1);
    s.spec = lerp(spec0.rgb * spec0.a, spec1.rgb * spec1.a, w1);
    s.spec_a = lerp(spec0.a, spec1.a, w1);
    s.rough = lerp(comp0.x, comp1.x, w1);
    s.cavity = lerp(lerp(comp0.y, comp1.y, w1), 1.0f, w2);
    s.metal_keep = lerp(lerp(saturate(1.0f - comp0.z), saturate(1.0f - comp1.z), w1), 1.0f, w2);
    s.n = spl3_ts_to_world(f, lerp(ts01, float3(n2, bpl_unpack_z(n2)), w2));
    return s;
}

// Lerps a composite layer's maps (k = diffuse, k + 1 = specular, k + 2 = components) into `s` at weight w.
void spb_lerp_layer(inout BplSurface s, MaterialPass p, float2 uv, uint k, float w) {
    const float4 spec = bp_tex(p, k + 1u, uv);
    const float4 comp = bp_tex(p, k + 2u, uv);
    s.albedo = (1.0f - w) * s.albedo + w * bp_tex(p, k, uv).rgb;
    s.spec = s.spec * (1.0f - w) + spec.rgb * spec.a * w;
    s.spec_a = (1.0f - w) * s.spec_a + w * spec.a;
    s.rough = (1.0f - w) * s.rough + w * comp.x;
    s.cavity = (1.0f - w) * s.cavity + w * comp.y;
    s.metal_keep = (1.0f - w) * s.metal_keep + w * saturate(1.0f - comp.z);
}

// ps_09603AC53980A7F3_e000_f47fa3612437.ll:797-1175: spb_blend3_surface's third normal grown into a third composite
// layer. One mask at uv * (0.5, 0.125) weighs layer1 by w1 = sat((BLEND.x - sat(mask)) * 4/3), then layer2 by
// w2 = sat((BLEND.y - sat(mask)) * 4/3); every layer's normal takes the wave map at uv / 2.
// k 0-3 = layer0 diffuse, specular, components, normals; 4 = wave; 5-8 = layer1's four; 9 = mask; 10-13 = layer2's.
BplSurface spb_blend3_layers_surface(VSOut i, MaterialPass p, BplFrame f) {
    const float2 wave = bp_tex(p, 4u, i.uv * 0.5f).rg;
    const float mask = saturate(bp_tex(p, 9u, i.uv * float2(0.5f, 0.125f)).r);
    const float w1 = saturate((i.blend.x - mask) * 1.33333337f);
    const float w2 = saturate((i.blend.y - mask) * 1.33333337f);
    const float3 ts01 = lerp(bpl_detail_ts(bp_tex(p, 3u, i.uv).rg, wave), bpl_detail_ts(bp_tex(p, 8u, i.uv).rg, wave), w1);
    const float3 ts = lerp(ts01, bpl_detail_ts(bp_tex(p, 13u, i.uv).rg, wave), w2);
    BplSurface s = bpl_composite_surface(i, p, spl3_ts_to_world(f, ts));
    spb_lerp_layer(s, p, i.uv, 5u, w1);
    spb_lerp_layer(s, p, i.uv, 10u, w2);
    return s;
}

// The one-layer glow surface of e5687acffd (ps_F654BC269D0F03CB_e000_6e4308b91456.ll:797-934, :962-984) and
// 5e1ea706d7: spb_lm_static_layers3's with one layer of weight w = sat(BLEND.x - sat(mask * 0.75 + 0.32)). 89ef's detail
// normal lerps toward the layer normal, cavity and metal_keep toward 1, and `glow` is glow_tint * w faded in over
// 2-5 m and out over 30-35 m. k 0-3 = composite diffuse, specular, components, normals; 4 = the wave normal (uv / 2);
// 5 = the layer mask; 6 = the layer normal.
BplSurface spb_layer_glow_surface(VSOut i, MaterialPass p, BplFrame f, float3 glow_tint, out float3 glow) {
    const float3 base = bpl_detail_ts(bp_tex(p, 3u, i.uv).rg, bp_tex(p, 4u, i.uv * 0.5f).rg);
    const float2 lxy = bpl_unpack_xy(bp_tex(p, 6u, i.uv).rg);
    const float w = saturate(i.blend.x - saturate(bp_tex(p, 5u, i.uv).x * 0.75f + 0.319999993f));
    const float3 r = (1.0f - w) * base + w * float3(lxy, bpl_unpack_z(lxy));
    const float3 nw = r.x * f.t + r.y * f.b + r.z * f.n0;
    BplSurface s = bpl_composite_surface(i, p, nw * rsqrt(dot(nw, nw)));
    s.cavity = (1.0f - w) * s.cavity + w;
    s.metal_keep = (1.0f - w) * s.metal_keep + w;
    const float fade = (1.0f - saturate((f.dist - 30.0f) * 0.200000003f)) * saturate((f.dist - 2.0f) * 0.333333343f);
    glow = fade * glow_tint * w;
    return s;
}

// The same glow surface with three layers over one mask and one layer normal (ps_219522002E05ED05_e000_3f3542f908e9.ll
// :827-968, :1015-1081): w = sat(BLEND - sat(mask * 0.75 + 0.32)) per channel, each layer in turn lerping the normal
// toward the layer normal, cavity and metal_keep toward 1 and the glow toward its own tint x the 2-35 m fade.
BplSurface spb_layer_glow3_surface(VSOut i, MaterialPass p, BplFrame f, float3 tint1, float3 tint2, float3 tint3, out float3 glow) {
    const float3 base = bpl_detail_ts(bp_tex(p, 3u, i.uv).rg, bp_tex(p, 4u, i.uv * 0.5f).rg);
    const float2 lxy = bpl_unpack_xy(bp_tex(p, 6u, i.uv).rg);
    const float3 layer_n = float3(lxy, bpl_unpack_z(lxy));
    const float3 w = saturate(i.blend.xyz - saturate(bp_tex(p, 5u, i.uv).x * 0.75f + 0.319999993f));
    float3 r = (1.0f - w.x) * base + w.x * layer_n;
    r = (1.0f - w.y) * r + w.y * layer_n;
    r = (1.0f - w.z) * r + w.z * layer_n;
    const float3 nw = r.x * f.t + r.y * f.b + r.z * f.n0;
    BplSurface s = bpl_composite_surface(i, p, nw * rsqrt(dot(nw, nw)));
    const float fade = (1.0f - saturate((f.dist - 30.0f) * 0.200000003f)) * saturate((f.dist - 2.0f) * 0.333333343f);
    glow = fade * tint1 * w.x;
    [unroll] for (uint k = 0u; k < 3u; ++k) {
        s.cavity = (1.0f - w[k]) * s.cavity + w[k];
        s.metal_keep = (1.0f - w[k]) * s.metal_keep + w[k];
    }
    glow = glow * (1.0f - w.y) + fade * tint2 * w.y;
    glow = glow * (1.0f - w.z) + fade * tint3 * w.z;
    return s;
}

#endif

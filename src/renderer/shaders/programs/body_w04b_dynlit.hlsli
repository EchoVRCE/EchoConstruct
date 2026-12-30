// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// Two G-LIT-DECAL-LM-VOL-REFL-MP-2T surfaces on a7835349a1de's volume-lit skeleton (spd3_volume_lit: AO at LIGHTUV,
// the irradiance volume, probe, lights gated on 0x8, fog). Outside the surface block their DXIL matches
// a7835349a1de's line for line once SSA names and labels are normalised. Included by their modules.
#ifndef SPB_W04B_DYNLIT
#define SPB_W04B_DYNLIT

// Body 0a9ddb59dc's surface (ps_0671E60DB708B349_e000_818d1457b29b.ll:808-1010), every map at uv. Layer 1
// (BLEND.x x mask1) swaps in a tinted metal: albedo tint, F0 lerp(0.0230, 0.692, tint), specular.a 0.852, metal
// factor 1. Layer 2 (BLEND.y x sat(mask offset + mask2)) adds its emissive plus a rim term
// pow(|1 - 0.219 (1 - n.v)|, 16.4), and lerps the metal factor to 1. The emissive seeds the decal accumulator.
// k 0 = composite_diffuse, 1 = composite_specular, 2 = composite_components, 3 = composite_normals, 4 = layer 1's
// mask, 5 = layer 2's mask. matparamcb dwords: 0-2 layer 1's albedo tint, 4 layer 2's emissive intensity, 8-10 its
// rim tint, 12-14 its emissive tint, 16 its mask offset, 17 its rim intensity.
float4 spw04b_metal_rim_layers(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float2 xy = bpl_unpack_xy(bp_tex(p, 3u, i.uv).rg);
    const float3 nm = (xy.x * f.t + xy.y * f.b) + bpl_unpack_z(xy) * f.n0;
    const float3 n = nm * rsqrt(dot(nm, nm));
    const float3 albedo = bp_tex(p, 0u, i.uv).rgb;
    const float4 spec = bp_tex(p, 1u, i.uv);
    const float3 comp = bp_tex(p, 2u, i.uv).rgb;

    const float3 tint1 = spd3_srgb_param(p, 0u);
    const float3 f0_tint = (0.0230473001f - tint1 * 0.0230473001f) + tint1 * 0.692111075f;
    const float rim = clamp(exp2(log2(abs(1.0f - (1.0f - dot(f.v, n)) * 0.218999997f)) * 16.3990002f), 0.0f, 1.0f);
    const float3 emissive2 = spd3_srgb_param(p, 32u) * bp_matparam(p, 68u) * rim + spd3_srgb_param(p, 48u) * bp_matparam(p, 16u);
    const float m1 = saturate(i.blend.x) * saturate(bp_tex(p, 4u, i.uv).x);
    const float m2 = saturate(i.blend.y) * saturate(bp_matparam(p, 64u) + bp_tex(p, 5u, i.uv).x);

    BplSurface s;
    s.albedo = (1.0f - m1) * albedo + m1 * tint1;
    s.spec = spec.rgb * spec.a * (1.0f - m1) + m1 * f0_tint;
    s.spec_a = (1.0f - m1) * spec.a + m1 * 0.852100015f;
    s.rough = comp.x;
    s.cavity = comp.y;
    s.metal_keep = (1.0f - m2) * ((1.0f - m1) * saturate(1.0f - comp.z) + m1) + m2;
    s.n = n;
    return spd3_volume_lit(i, f, s, m2 * emissive2);
}

// 88d7738e9fe6's surface (ps_316117A653038BA3_e000_88d7738e9fe6.ll:844-1026), the payload's lights, every map at uv.
// Emissive: layer 0's map x tint0 x intensity0, plus flat tint1 x intensity1 under m1 = sat(BLEND.x) x sat(mask1.x)
// and tint2 x intensity2 under m2 = sat(BLEND.y) x sat(mask2.x); the metal factor adds m1 + m2 unclamped. Layer 3
// (m3 = sat(BLEND.z) x sat(offset + noise.x)) fades all of it out: the tangent normal toward (0, 0, 1), albedo,
// F0, specular.a and emissive toward 0, cavity and the metal factor toward 1, roughness toward 0.447.
// k 0 = composite_diffuse, 1 = composite_specular, 2 = composite_components, 3 = composite_normals, 4 = mask1
// (mouth), 5 = layer 0's emissive (neon), 6 = mask2 (headlights), 7 = layer 3's noise. matparamcb dwords: 0 layer 2's
// intensity, 4-6 its tint, 8 layer 0's intensity, 12-14 layer 1's tint, 16 its intensity, 17 layer 3's mask offset,
// 20-22 layer 0's tint.
float4 spw04b_light_layers(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float m3 = saturate(i.blend.z) * saturate(bp_matparam(p, 68u) + bp_tex(p, 7u, i.uv).x);
    const float keep3 = 1.0f - m3;
    const float2 xy = bpl_unpack_xy(bp_tex(p, 3u, i.uv).rg);
    const float3 nm = (keep3 * xy.x * f.t + keep3 * xy.y * f.b) + (keep3 * bpl_unpack_z(xy) + m3) * f.n0;
    const float3 n = nm * rsqrt(dot(nm, nm));
    const float3 albedo = bp_tex(p, 0u, i.uv).rgb;
    const float4 spec = bp_tex(p, 1u, i.uv);
    const float3 comp = bp_tex(p, 2u, i.uv).rgb;

    const float m1 = saturate(i.blend.x) * saturate(bp_tex(p, 4u, i.uv).x);
    const float m2 = saturate(i.blend.y) * saturate(bp_tex(p, 6u, i.uv).x);
    const float3 e0 = bp_matparam(p, 32u) * bp_tex(p, 5u, i.uv).rgb * spd3_srgb_param(p, 80u);
    const float3 emissive = e0 + spd3_srgb_param(p, 48u) * bp_matparam(p, 64u) * m1
                            + spd3_srgb_param(p, 16u) * bp_matparam(p, 0u) * m2;

    BplSurface s;
    s.albedo = keep3 * albedo;
    s.spec = spec.rgb * spec.a * keep3;
    s.spec_a = keep3 * spec.a;
    s.rough = keep3 * comp.x + m3 * 0.447210014f;
    s.cavity = keep3 * comp.y + m3;
    s.metal_keep = keep3 * (saturate(1.0f - comp.z) + m1 + m2) + m3;
    s.n = n;
    return spd3_volume_lit(i, f, s, keep3 * emissive);
}

// 15fd6787f634's surface (ps_2459C7FC55565805_e000_15fd6787f634.ll:836-1031), 88d7's skeleton with flat material
// constants: albedo = the colour map x COLOR, F0 lerps 0.025 -> 0.1 by it, specular.a 0.1, roughness 0.19, cavity 1.
// Emissive: map 0 x tint0 x intensity0, plus map 1 x tint1 x intensity1 x sat(BLEND.x) / 2; the metal factor is
// 1 + sat(BLEND.x) / 2. m = sat(BLEND.y) x sat(offset + noise.x) fades it all out as 88d7's layer 3 does.
// k 0 = normals, 1 = the noise mask, 2 = colour, 3 = layer 0's emissive, 4 = layer 1's emissive. matparamcb dwords:
// 0 the mask offset, 1 layer 0's intensity, 4-6 layer 1's tint, 8 its intensity, 12-14 layer 0's tint.
float4 spw04b_tinted_glow_layers(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float m = saturate(i.blend.y) * saturate(bp_matparam(p, 0u) + bp_tex(p, 1u, i.uv).x);
    const float keep = 1.0f - m;
    const float2 xy = bpl_unpack_xy(bp_tex(p, 0u, i.uv).rg);
    const float3 nm = (keep * xy.x * f.t + keep * xy.y * f.b) + (keep * bpl_unpack_z(xy) + m) * f.n0;
    const float3 albedo = bp_tex(p, 2u, i.uv).rgb * i.vtxcol;
    const float glow1 = saturate(i.blend.x) * 0.5f;
    const float3 e0 = bp_matparam(p, 4u) * bp_tex(p, 3u, i.uv).rgb * spd3_srgb_param(p, 48u);
    const float3 e1 = bp_matparam(p, 32u) * bp_tex(p, 4u, i.uv).rgb * spd3_srgb_param(p, 16u) * glow1;

    BplSurface s;
    s.albedo = keep * albedo;
    s.spec = keep * (0.0250000004f - albedo * 0.0250000004f + albedo * 0.100000001f);
    s.spec_a = keep * 0.100000001f;
    s.rough = keep * 0.189999998f + m * 0.447210014f;
    s.cavity = 1.0f;
    s.metal_keep = keep * (1.0f + glow1) + m;
    s.n = nm * rsqrt(dot(nm, nm));
    return spd3_volume_lit(i, f, s, keep * (e0 + e1));
}

// Body a6c28acea2's surface (ps_5F73792EDF017B55_e000_844a0df1d5be.ll:794-851): a glossy screen with no maps but
// its emissive. Constant albedo 0.0242, F0 0.0033, specular.a 1 (so no volume diffuse), roughness 0.2, cavity 1,
// metal factor 1, the vertex normal. Its emissive blends layer 0's map at (u, 2v) toward layer 1's (the same map,
// v scrolled by layer1_emissive_map_voffset, a fixed red tint) by sat(1.667 (1 - sat(1 - sat(offset + mask)))).
// The stock samples layer 0 through sampler_1, layer 1 through sampler_2 and the mask through sampler_0; bp_tex
// has one (wrap) sampler. k 0 = the emissive map, 1 = layer 1's blend mask. matparamcb dwords: 0 the mask offset,
// 1 the v offset, 2 / 3 layer 0 / 1's emissive intensity.
float4 spw04b_scroll_screen(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float2 uv = float2(i.uv.x, i.uv.y * 2.0f);
    const float3 e0 = bp_matparam(p, 8u) * bp_tex(p, 0u, uv).rgb;
    const float3 e1 = bp_tex(p, 0u, float2(uv.x, bp_matparam(p, 4u) + uv.y)).rgb
                      * float3(0.363604456f, 0.0090214815f, 0.0242230203f) * bp_matparam(p, 12u);
    const float w = saturate((1.0f - saturate(1.0f - saturate(bp_matparam(p, 0u) + bp_tex(p, 1u, uv).x))) * 1.66666663f);

    BplSurface s;
    s.albedo = float3(0.0242408253f, 0.0242408253f, 0.0242408253f);
    s.spec = float3(0.00330272294f, 0.00330272294f, 0.00330272294f);
    s.spec_a = 1.0f;
    s.rough = 0.200000003f;
    s.cavity = 1.0f;
    s.metal_keep = 1.0f;
    s.n = f.n0;
    return spd3_volume_lit(i, f, s, e0 * (1.0f - w) + e1 * w);
}

#endif

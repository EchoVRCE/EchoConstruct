// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=94d36d08697b fn=sp_94d36d08697b
// @slots 20,23,22,21,24
// @oracle set=4D2D4990A49C5F73 element=0 model=dynlit3 live=1
// G-LIT-DECAL-LM-VOL-REFL-2T (body 64f36051f4, combustion's dynamic meshes): 80c822dae49e's volume-lit skeleton on
// spd3_swatch's surface split into two layers by a height mask (ps_4D2D4990A49C5F73_e000_94d36d08697b.ll:796-1024).
// Layer 1 covers where BLEND.x rises above the mask: w = saturate((BLEND.x - saturate(hgt.r)) * 100). Both layers
// read the same wave detail normal and the same specular swatch; layer 1 swaps the albedo swatch (by 0.4 w) and the
// roughness 0.221 for 0.2. Specular.a 0.1, cavity and the metal factor 1. k 0 = cmn_variation_paint_a_wave_nml,
// 1 = cyn_color_swatch_grey_50_clr (layer 0 albedo), 2 = cyn_color_swatch_grey_75_clr (specular), 3 =
// cyn_color_swatch_grey_25_clr (layer 1 albedo), 4 = mpl_plastic_a_tile_dots_hgt. The stock samples the mask with
// its sampler_1 and the rest with sampler_0; the preview has one material sampler. The decal loop folds to 0 with
// the preview's empty clusters, as 89ef13630939's does. SV_Target1 (velocity) is not modelled.

// The swatch template's 5 % detail normal in tangent space. :808-821
float3 sp_94d36d08697b_detail(float2 rg) {
    return float3(rg * 0.100000001f - 0.0500000007f, (bpl_unpack_z(bpl_unpack_xy(rg)) - 1.0f) * 0.0500000007f + 1.0f);
}

// :862-868 (and again :936-940 for the albedo): the layer-1 weight.
float sp_94d36d08697b_layer1(VSOut i, MaterialPass p) {
    return saturate((i.blend.x - saturate(bp_tex(p, 4u, i.uv).r)) * 100.0f);
}

// tint * albedo, a quarter of the way to tint: the swatch template's F0. :893-908
float3 sp_94d36d08697b_f0(float3 tint, float3 albedo) {
    return (tint - tint * albedo) * 0.25f + tint * albedo;
}

float4 sp_94d36d08697b(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float2 rg = bp_tex(p, 0u, i.uv).rg;
    const float3 d0 = sp_94d36d08697b_detail(rg);
    const float3 d1 = sp_94d36d08697b_detail(rg);
    const float wn = sp_94d36d08697b_layer1(i, p);
    const float3 d = (1.0f - wn) * d0 + wn * d1;
    const float3 n = d.x * f.t + d.y * f.b + d.z * f.n0;

    const float3 albedo0 = bp_tex(p, 1u, i.uv).rgb;
    const float3 albedo1 = bp_tex(p, 3u, i.uv).rgb;
    const float3 tint = bp_tex(p, 2u, i.uv).rgb * 0.100000001f;
    const float w = sp_94d36d08697b_layer1(i, p);
    const float wa = w * 0.400000006f;

    BplSurface s;
    s.albedo = (1.0f - wa) * albedo0 + wa * albedo1;
    s.spec = (1.0f - w) * sp_94d36d08697b_f0(tint, albedo0) + w * sp_94d36d08697b_f0(tint, albedo1);
    s.spec_a = 0.100000001f;
    s.rough = (1.0f - w) * 0.221000001f + w * 0.200000003f;
    s.cavity = 1.0f;
    s.metal_keep = 1.0f;
    s.n = n * rsqrt(dot(n, n));
    return spd3_volume_lit(i, f, s, float3(0.0f, 0.0f, 0.0f));
}

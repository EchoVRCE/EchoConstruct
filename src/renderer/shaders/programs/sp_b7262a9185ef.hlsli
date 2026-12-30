// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=b7262a9185ef fn=sp_b7262a9185ef
// @slots 32,30,29,31,37,35,36
// @oracle set=C421EF8F8D0C87EF element=0 model=volume_static live=1
// Body 2c0d9001f8's glow permutation (ps_C421EF8F8D0C87EF_e000_b7262a9185ef.ll:224-345): the wave normal at full
// strength, the albedo less 0.03 x a detail albedo map (k 5) at uv / 2, and a scrolling glow (k 6 at
// (u / 2 - t x 4.37e-8, (v - t) / 2)) x (0.0458, 0.3506, 0.3613) faded out over 5-20 m, seeding the decals' emissive.
float4 sp_b7262a9185ef(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    const float2 half_uv = i.uv * 0.5f;
    const float3 n = bpl_detail_normal_k(f, bp_tex(p, 3u, i.uv).rg, bp_tex(p, 4u, half_uv).rg, 1.0f);
    BplSurface s = bpl_composite_surface(i, p, n);
    s.albedo = s.albedo - bp_tex(p, 5u, half_uv).rgb * 0.0299999993f;
    const float2 glow_uv = float2(half_uv.x - shader_time * 4.37113883e-08f, (i.uv.y - shader_time) * 0.5f);
    const float3 glow = bp_tex(p, 6u, glow_uv).rgb * float3(0.045759201f, 0.350584388f, 0.361336112f);
    return sps_vol_static_lit_emissive(i, f, s, glow * (1.0f - saturate((f.dist - 5.0f) * 0.0666666701f)));
}

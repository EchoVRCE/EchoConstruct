// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=c52274501a08 fn=sp_c52274501a08
// @slots 30,30,33,31,29
// @param 0 0 layer0_emissive_intensity
// @param 4 0 layer0_emissive_tint_color
// @param 5 1 layer0_emissive_tint_color
// @param 6 2 layer0_emissive_tint_color
// @oracle set=CC05F8D7977CFFFD element=0 model=dynlit3 live=1
// 94a829628cb6's light strip on ps_CC05F8D7977CFFFD_e000_c52274501a08.ll without the emissive map: emissive =
// (COLOR.rgb * intensity) * tint^2.2. k 0 is not sampled (its slot repeats k 1's); slots traced per sample site.
float4 sp_c52274501a08(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    float3 emissive;
    const BplSurface s = bpl_strip_surface_k(i, p, f, false, true, emissive);
    return float4(spd3_volume_radiance_with(i, f, s, emissive, RT_LIGHTS_STATIC, i.lpidx >> 16, false), 1.0f);
}

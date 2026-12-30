// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=94a829628cb6 fn=sp_94a829628cb6
// @slots 34,33,31,29,32
// @param 0 0 layer0_emissive_intensity
// @param 4 0 layer0_emissive_tint_color
// @param 5 1 layer0_emissive_tint_color
// @param 6 2 layer0_emissive_tint_color
// @oracle set=5F5F6E5D78610D8D element=0 model=dynlit3 live=1
// G-LIT-DECAL-LM-VOL-MP-2T body 09af290c28, a light strip on static instances: F293's surface and emissive
// (bpl_strip_surface) lit as W04d's static-volume bodies are (spb_w04d_vol_static_layer: probe and light mask from LPIDX,
// AO0 not occluding the volume diffuse, the engine's default irradiance set). The decal clusters stay empty in the
// oracle; not modelled: SV_Target1.
float4 sp_94a829628cb6(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    float3 emissive;
    const BplSurface s = bpl_strip_surface(i, p, f, emissive);
    return float4(spd3_volume_radiance_with(i, f, s, emissive, RT_LIGHTS_STATIC, i.lpidx >> 16, false), 1.0f);
}

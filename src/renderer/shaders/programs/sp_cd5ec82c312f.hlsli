// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=cd5ec82c312f fn=sp_cd5ec82c312f
// @slots 35,33,31,30,32
// @oracle set=454505405BEC4369 element=0 model=dynlit3 live=1
// 94a829628cb6's light strip on ps_454505405BEC4369_e000_cd5ec82c312f.ll without the intensity * tint^2.2 factor
// (the stock reads no matparamcb): emissive = ems.rgb * COLOR.rgb. Slots traced per sample site.
float4 sp_cd5ec82c312f(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    float3 emissive;
    const BplSurface s = bpl_strip_surface_k(i, p, f, true, false, emissive);
    return float4(spd3_volume_radiance_with(i, f, s, emissive, RT_LIGHTS_STATIC, i.lpidx >> 16, false), 1.0f);
}

// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=9e4a9f2ff4b5 fn=sp_9e4a9f2ff4b5
// @slots 19,20,21
// @param 12 0 layer0.basecolor.tint
// @param 13 1 layer0.basecolor.tint
// @param 14 2 layer0.basecolor.tint
// @param 15 0 layer0.basecolor.intensity
// @param 32 0 layer0.specular.metallicoffset
// @param 33 0 layer0.specular.sqrtroughness
// @param 34 0 layer0.specular.basecolortintoffset
// @param 35 0 layer0.specular.diffuseintensity
// @param 41 0 layer0.emissive.tint
// @param 42 1 layer0.emissive.tint
// @param 43 2 layer0.emissive.tint
// @param 44 0 layer0.emissive.intensity
// @param 142 0 opacityscale
// @param 144 0 emissivescale
// @oracle set=07BE402FF56DBD50 element=0 model=dynlit3 live=1
// fc2d07ec8045's disc body as a LODFADE volume-lit translucent (ps_07BE402FF56DBD50_e000_9e4a9f2ff4b5.ll): no decal
// clusters, the lights under gate 0x10 (:1886, :2251, :2717), the emissive x COLOR.rgb (:979-990), and alpha =
// opacityscale x LODFADE x the basecolor and emissive maps' alphas (:3521-3527). LODFADE is 1 in the preview.
float4 sp_9e4a9f2ff4b5(VSOut i, MaterialPass p) {
    Spd3DiscSurface d = spd3_disc_surface(i, p, 164u, 176u, 576u);
    d.emissive *= i.vtxcol;
    const float alpha = bp_matparam(p, 568u) * bp_tex(p, 0u, i.uv).a * bp_tex(p, 2u, i.uv).a;
    return float4(spd3_disc_radiance(i, d, RT_LIGHTS_VOLUME), alpha);
}

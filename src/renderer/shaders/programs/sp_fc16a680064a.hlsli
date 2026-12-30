// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=fc16a680064a fn=sp_fc16a680064a
// @slots 22,23,24,26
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
// @param 57 0 layer0.emissive.uvtransform.uscale
// @param 58 0 layer0.emissive.uvtransform.vscale
// @param 59 0 layer0.emissive.uvtransform.uoffset
// @param 60 0 layer0.emissive.uvtransform.voffset
// @param 62 0 layer0.emissive.uvtransform.scrollspeed
// @param 81 0 layer0.rimlighting.tint
// @param 82 1 layer0.rimlighting.tint
// @param 83 2 layer0.rimlighting.tint
// @param 84 0 layer0.rimlighting.intensity
// @param 85 0 layer0.rimlighting.invert
// @param 86 0 layer0.rimlighting.falloff
// @param 101 0 layer0.rimlighting.uvtransform.uscale
// @param 102 0 layer0.rimlighting.uvtransform.vscale
// @param 103 0 layer0.rimlighting.uvtransform.uoffset
// @param 104 0 layer0.rimlighting.uvtransform.voffset
// @param 106 0 layer0.rimlighting.uvtransform.scrollspeed
// @param 196 0 emissivescale
// @oracle set=092E51448BEAE03C element=3 model=dynlit3 live=1
// The disc's rim-lit body (ps_092E51448BEAE03C_e003_fc16a680064a.ll): spd3_disc_radiance on the vertex normal with the
// SSAO prepass pair (:1283-1296) and spd3_disc_rim_emissive. k 3 = the rim map.
float4 sp_fc16a680064a(VSOut i, MaterialPass p) {
    Spd3DiscSurface d = spd3_disc_surface(i, p, 164u, 176u, 784u);
    d.emissive = spd3_disc_rim_emissive(i, p, d.n);
    d.ssao = spv_ssao(i);
    return float4(spd3_disc_radiance(i, d), 1.0f);
}

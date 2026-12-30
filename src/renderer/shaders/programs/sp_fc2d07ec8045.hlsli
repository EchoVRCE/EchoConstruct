// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=fc2d07ec8045 fn=sp_fc2d07ec8045
// @slots 21,22,23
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
// @param 132 0 emissivescale
// @oracle set=1777E9278358BB8A element=6 model=dynlit3 live=1
// The disc's body (CR15FrisbeeCR, skinned; ps_1777E9278358BB8A_e006_fc2d07ec8045.ll): spd3_disc_radiance on the
// vertex normal.
float4 sp_fc2d07ec8045(VSOut i, MaterialPass p) { return float4(spd3_disc_radiance(i, spd3_disc_surface(i, p, 164u, 176u, 528u)), 1.0f); }

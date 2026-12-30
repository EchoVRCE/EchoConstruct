// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=4fa1655955e1 fn=sp_4fa1655955e1
// @slots 21,22,26,23,25
// @param 12 0 layer0.basecolor.tint
// @param 13 1 layer0.basecolor.tint
// @param 14 2 layer0.basecolor.tint
// @param 15 0 layer0.basecolor.intensity
// @param 32 0 layer0.specular.metallicoffset
// @param 33 0 layer0.specular.sqrtroughness
// @param 34 0 layer0.specular.basecolortintoffset
// @param 35 0 layer0.specular.diffuseintensity
// @param 41 0 layer0.normalmap.intensity
// @param 81 0 layer0.emissive.tint
// @param 82 1 layer0.emissive.tint
// @param 83 2 layer0.emissive.tint
// @param 84 0 layer0.emissive.intensity
// @param 172 0 emissivescale
// @oracle set=E2591E41B5BE5926 element=3 model=dynlit3 live=1
// The disc's body with a normal map (ps_E2591E41B5BE5926_e003_4fa1655955e1.ll): spd3_disc_radiance on the mapped
// normal; layer0.height_occlusion's map gives the cavity (.g, the volume's diffuse) and the specular occlusion (.b, the
// probe, the volume's specular and the lights' specular). k 3 = the normal map, 4 = height_occlusion.
float4 sp_4fa1655955e1(VSOut i, MaterialPass p) {
    Spd3DiscSurface d = spd3_disc_surface(i, p, 324u, 336u, 688u);
    d.n = spd3_disc_mapped_normal(i, bp_tex(p, 3u, i.uv).rg, bp_matparam(p, 164u));
    const float2 occlusion = bp_tex(p, 4u, i.uv).gb;
    d.cavity = occlusion.x;
    d.spec_occ = occlusion.y;
    return float4(spd3_disc_radiance(i, d), 1.0f);
}

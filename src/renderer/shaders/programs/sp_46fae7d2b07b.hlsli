// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=46fae7d2b07b fn=sp_46fae7d2b07b
// @slots 18,19,20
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
// @oracle set=15452003B5EDFAB6 element=28 model=static live=1
// 5526a45a7acf's disc with an emissive map in place of the normal and height_occlusion maps
// (ps_15452003B5EDFAB6_e028_46fae7d2b07b.ll): n is the vertex normal (:903-907), cavity = specular occlusion = 1, and the
// decal loop starts from emissive = valid x COLOR.rgb x emissive.tint x intensity x emissivescale x the map's rgb (:960-978).
#include "body_disc_sh_lightmap.hlsli"
float4 sp_46fae7d2b07b(VSOut i, MaterialPass p) {
    const float slice = float(i.arraytexidx);
    const float valid = uint(slice) != 0xFFFFFFFFu ? 1.0f : 0.0f;
    const float3 tint = float3(bp_matparam(p, 164u), bp_matparam(p, 168u), bp_matparam(p, 172u));
    const float3 emissive = valid * i.vtxcol * tint * bp_matparam(p, 176u) * bp_matparam(p, 528u) *
                            bp_tex_array(p, 2u, i.uv, slice).rgb;
    return float4(spb_dsl_rgb_n(i, p, normalize(i.normal), emissive, 1.0f, RT_LIGHTS_STATIC, float2(1.0f, 1.0f)), 1.0f);
}

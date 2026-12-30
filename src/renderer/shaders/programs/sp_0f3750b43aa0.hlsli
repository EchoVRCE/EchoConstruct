// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=0f3750b43aa0 fn=sp_0f3750b43aa0
// @slots 18,19,20,22,23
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
// @oracle set=15452003B5EDFAB6 element=13 model=static live=1
// spb_disc_sh_lightmap with every map at UV and the disc's emissive (k 4, spb_dsl_emissive). (ps_15452003B5EDFAB6_e013_0f3750b43aa0.ll)
#include "body_disc_sh_lightmap.hlsli"
float4 sp_0f3750b43aa0(VSOut i, MaterialPass p) { return spb_disc_sh_lightmap(i, p, i.uv, spb_dsl_emissive(i, p)); }

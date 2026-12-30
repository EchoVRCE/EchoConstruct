// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=5526a45a7acf fn=sp_5526a45a7acf
// @slots 18,19,20,22
// @param 12 0 layer0.basecolor.tint
// @param 13 1 layer0.basecolor.tint
// @param 14 2 layer0.basecolor.tint
// @param 15 0 layer0.basecolor.intensity
// @param 32 0 layer0.specular.metallicoffset
// @param 33 0 layer0.specular.sqrtroughness
// @param 34 0 layer0.specular.basecolortintoffset
// @param 35 0 layer0.specular.diffuseintensity
// @param 41 0 layer0.normalmap.intensity
// @param 53 0 layer0.normalmap.uvtransform.uscale
// @param 54 0 layer0.normalmap.uvtransform.vscale
// @param 55 0 layer0.normalmap.uvtransform.uoffset
// @param 56 0 layer0.normalmap.uvtransform.voffset
// @param 58 0 layer0.normalmap.uvtransform.scrollspeed
// @oracle set=15452003B5EDFAB6 element=19 model=static live=1
// spb_disc_sh_lightmap with the normal map at its SUVTransform (matparam 208, :980-987). (ps_15452003B5EDFAB6_e019_5526a45a7acf.ll)
#include "body_disc_sh_lightmap.hlsli"
float4 sp_5526a45a7acf(VSOut i, MaterialPass p) { return spb_disc_sh_lightmap(i, p, spb_dsl_uvtransform(i, p, 208u), float3(0.0f, 0.0f, 0.0f)); }

// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=7f3f97efeea6 fn=sp_7f3f97efeea6
// @slots 18,19,20
// @param 12 0 layer0.basecolor.tint
// @param 13 1 layer0.basecolor.tint
// @param 14 2 layer0.basecolor.tint
// @param 15 0 layer0.basecolor.intensity
// @param 32 0 layer0.specular.metallicoffset
// @param 33 0 layer0.specular.sqrtroughness
// @param 34 0 layer0.specular.basecolortintoffset
// @param 35 0 layer0.specular.diffuseintensity
// @param 41 0 layer0.normalmap.intensity
// @oracle set=151A2938342E811A element=0 model=static live=1
// b85289956e69's disc (spb_disc_sh_lightmap, every map at UV) without the height-occlusion map: cavity and the
// specular occlusion are 1 (ps_151A2938342E811A_e000_7f3f97efeea6.ll :821, :1594).
#include "body_disc_sh_lightmap.hlsli"
float4 sp_7f3f97efeea6(VSOut i, MaterialPass p) {
    return float4(spb_disc_sh_lightmap_rgb(i, p, i.uv, float3(0.0f, 0.0f, 0.0f), 1.0f, RT_LIGHTS_STATIC,
                                          float2(1.0f, 1.0f)), 1.0f);
}

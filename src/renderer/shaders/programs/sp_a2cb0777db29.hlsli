// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=a2cb0777db29 fn=sp_a2cb0777db29
// @slots 16,15
// @param 0 0 k_emissive_scale
// @oracle set=9FC718096DEF7851 element=0 model=unlit live=1
// G-UNLIT-MP-1T body 5ab03180d0: a held grenade's base + rim emissive (body_w07_unlit.hlsli).
#include "body_w07_unlit.hlsli"
float4 sp_a2cb0777db29(VSOut i, MaterialPass p) { return spb_w07_two_emissive(i, p, float3(0.282631963f, 4.28205442f, 46.7889977f), float3(0.171644241f, 8.84220505f, 26.066f)); }

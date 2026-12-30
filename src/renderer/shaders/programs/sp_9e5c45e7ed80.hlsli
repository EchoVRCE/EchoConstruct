// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=9e5c45e7ed80 fn=sp_9e5c45e7ed80
// @slots 16,15
// @param 0 0 k_emissive_scale
// @oracle set=82C013A80E542F31 element=0 model=unlit live=1
// G-UNLIT-MP-1T body 5ab03180d0: a held grenade's base + rim emissive (body_w07_unlit.hlsli).
#include "body_w07_unlit.hlsli"
float4 sp_9e5c45e7ed80(VSOut i, MaterialPass p) { return spb_w07_two_emissive(i, p, float3(10.7746191f, 46.7889977f, 7.19589806f), float3(6.00250578f, 26.066f, 4.00881147f)); }

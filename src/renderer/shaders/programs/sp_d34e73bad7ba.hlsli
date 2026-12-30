// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=d34e73bad7ba fn=sp_d34e73bad7ba
// @slots 16,15
// @param 0 0 k_emissive_scale
// @oracle set=E1FCDD1C7DE3FAFB element=0 model=unlit live=1
// G-UNLIT-MP-1T body 5ab03180d0: a held grenade's base + rim emissive (body_w07_unlit.hlsli).
#include "body_w07_unlit.hlsli"
float4 sp_d34e73bad7ba(VSOut i, MaterialPass p) { return spb_w07_two_emissive(i, p, float3(46.7889977f, 2.31294274f, 18.1966972f), float3(26.066f, 0.330093056f, 7.99274921f)); }

// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=e873eeaf2c76 fn=sp_e873eeaf2c76
// @slots 16,15
// @param 0 0 k_emissive_scale
// @oracle set=B7A65B07BF252ECD element=0 model=unlit live=1
// G-UNLIT-MP-1T body 5ab03180d0: a held grenade's base + rim emissive (body_w07_unlit.hlsli).
#include "body_w07_unlit.hlsli"
float4 sp_e873eeaf2c76(VSOut i, MaterialPass p) { return spb_w07_two_emissive(i, p, float3(0.282631963f, 46.7889977f, 26.8175621f), float3(7.87519836f, 26.066f, 20.5742416f)); }

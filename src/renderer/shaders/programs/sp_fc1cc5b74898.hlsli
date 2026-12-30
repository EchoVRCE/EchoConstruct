// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=fc1cc5b74898 fn=sp_fc1cc5b74898
// @slots 17,18,15,16
// @param 0 0 k_alpha
// @param 1 0 layer0_emissive_intensity
// @oracle set=BA023B37CA7F49E3 element=0 model=unlit live=1
// G-LIT-MP-1T body 67ea35fc31: 8edc17d2bf's scrolling translucent emissive with layer A tinted in red too (:532-580).
#include "body_unlit_scan.hlsli"
float4 sp_fc1cc5b74898(VSOut i, MaterialPass p) { return spb_unlit_scan_rgb(i, p, float3(0.0090214815f, 0.632043123f, 1.0f), float3(0.00360859255f, 0.252817243f, 0.400000006f), float3(0.0440248325f, 3.08437061f, 4.88000011f)); }

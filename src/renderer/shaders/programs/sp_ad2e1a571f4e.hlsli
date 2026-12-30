// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=ad2e1a571f4e fn=sp_ad2e1a571f4e
// @slots 15
// @param 0 0 layer0_emissive_intensity
// @oracle set=1ACDA953365FEC8D element=0 model=unlit live=1
// @target1 unit
// G-LIT-MP-2T body ddabbd5abe: a scrolling emissive channel map (body_w07_unlit.hlsli).
#include "body_w07_unlit.hlsli"
float4 sp_ad2e1a571f4e(VSOut i, MaterialPass p) { return spb_w07_scroll_emissive(i, p, float3(1.0f, 0.263174653f, 0.464740664f)); }

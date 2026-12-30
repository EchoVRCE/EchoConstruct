// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=000593da3cb1 fn=sp_000593da3cb1
// @slots 19,16,17
// @oracle set=F5421225629A0D1F element=0 model=w04e live=1
// @target1 unit
// Combustion's outside glow (blend 12): spb_rim_glow_layered, red-green constants (blue x pow(0, 2.2) = 0).
#include "body_rim_glow.hlsli"
float4 sp_000593da3cb1(VSOut i, MaterialPass p) {
    return spb_rim_glow_layered(i, p, float3(0.7518944144248962f, 0.18698878586292267f, 0.0f),
                                float3(11.278416633605957f, 2.8048317432403564f, 0.0f), true, 1.0f);
}

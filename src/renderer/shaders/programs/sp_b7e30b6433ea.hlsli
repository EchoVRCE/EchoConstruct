// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=b7e30b6433ea fn=sp_b7e30b6433ea
// @slots 15,16,17,18,19
// @oracle set=A954F37127150209 element=0 model=w04e live=1
// @target1 unit
// Dyson's dome white scrolling glow (blend 12), spb_rim_glow_flow with grey constants. SV_Target1 is
// sat(1 + sat(BLEND.y)) = 1.
#include "body_rim_glow.hlsli"
float4 sp_b7e30b6433ea(VSOut i, MaterialPass p) {
    return spb_rim_glow_flow(i, p, float3(0.200000003f, 0.200000003f, 0.200000003f), float3(0.100000001f, 0.100000001f, 0.100000001f),
                             float3(2.23000002f, 2.23000002f, 2.23000002f), false);
}

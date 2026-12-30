// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=bedef5134caf fn=sp_bedef5134caf
// @slots 15,16,17,18,19
// @oracle set=02EFD371F55ED5D7 element=0 model=w04e live=1
// @target1 unit
// Dyson's orange scrolling glow (blend 12), faded out like 7f70146c34ca. Layer 0's and the glow's blue are
// x pow(0, 2.2) = 0. SV_Target1 is sat(1 + sat(BLEND.y)) = 1.
#include "body_rim_glow.hlsli"
float4 sp_bedef5134caf(VSOut i, MaterialPass p) {
    return spb_rim_glow_flow(i, p, float3(0.400000006f, 0.0939580873f, 0.0f), float3(0.25f, 0.0946689695f, 0.025286261f),
                             float3(2.23000002f, 0.523816347f, 0.0f), true);
}

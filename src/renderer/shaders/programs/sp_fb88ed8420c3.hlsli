// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=fb88ed8420c3 fn=sp_fb88ed8420c3
// @slots 15,16,17,18,19
// @oracle set=728374BEEE1B6337 element=0 model=w04e live=1
// @target1 unit
// Dyson's orange scrolling glow (blend 12): bedef5134caf's constants without the far fades. SV_Target1 is
// sat(1 + sat(BLEND.y)) = 1.
#include "body_rim_glow.hlsli"
float4 sp_fb88ed8420c3(VSOut i, MaterialPass p) {
    return spb_rim_glow_flow(i, p, float3(0.400000006f, 0.0939580873f, 0.0f), float3(0.25f, 0.0946689695f, 0.025286261f),
                             float3(2.23000002f, 0.523816347f, 0.0f), false);
}

// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=346ec64296a7 fn=sp_346ec64296a7
// @slots 15,16,17,18,19
// @oracle set=F030A96F70E60017 element=0 model=w04e live=1
// @target1 unit
// Dyson's dome scrolling glow (blend 12, ps_F030A96F70E60017_e000_346ec64296a7.ll:470-560). SV_Target1 is
// sat(1 + sat(BLEND.y)) = 1. Layer 0: k 4 x COLOR x (0.3 pow(0, 2.2) = 0, 0.1198, 0.2625) faded in over 1-4 m, a =
// sat(COLOR.a pow(k 4 .a, 2.2)); sat(BLEND.x) lerps it toward (k 3 .rgb x 50, sat(pow(k 3 .a, 2.2))), and the min
// keeps the lower. Layer 1, x sat(BLEND.y): two k 0 taps scrolled over the k 2 flow-distorted uv x the exposure-divided
// (0.1102, 1.628, 2.23) on a fresnel(0.64, 2.759) rim faded in over 0.3-3 m, plus k 1 x COLOR x (0.05583, 0.158, 0.25)
// faded in over 1-2 m; a = sat(COLOR.a pow(k 1 .a, 2.2)). k 4 is at UV1.xy, k 2 at UV1.zw x 2, k 3 at UV23.
// [I] UV1.zw and UV23 are the VS's TEXCOORD1 and TEXCOORD2 (vs_F030A96F70E60017); the preview has one UV set, i.uv.
#include "body_rim_glow.hlsli"
float4 sp_346ec64296a7(VSOut i, MaterialPass p) {
    return spb_rim_glow_flow(i, p, float3(0.0f, 0.119788192f, 0.262540996f), float3(0.0558275208f, 0.158010781f, 0.25f),
                             float3(0.110236645f, 1.62772036f, 2.23000002f), false);
}

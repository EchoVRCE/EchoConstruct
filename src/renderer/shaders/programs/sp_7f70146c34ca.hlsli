// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=7f70146c34ca fn=sp_7f70146c34ca
// @slots 15,16,17,18,19
// @oracle set=D0D04080EF64891D element=0 model=w04e live=1
// @target1 unit
// Dyson's dome scrolling glow (blend 12), 346ec64296a7's constants with layer 0 and the rim faded out over 4-16 m and
// the scan over 4-20 m. Layer 0's red is 0.3 pow(0, 2.2) = 0. SV_Target1 is sat(1 + sat(BLEND.y)) = 1.
#include "body_rim_glow.hlsli"
float4 sp_7f70146c34ca(VSOut i, MaterialPass p) {
    return spb_rim_glow_flow(i, p, float3(0.0f, 0.119788192f, 0.262540996f), float3(0.0558275208f, 0.158010781f, 0.25f),
                             float3(0.106539547f, 1.62772036f, 2.23000002f), true);
}

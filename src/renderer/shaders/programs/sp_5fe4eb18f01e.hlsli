// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=5fe4eb18f01e fn=sp_5fe4eb18f01e
// @slots 18,16
// @oracle set=1D5087895B81C381 element=0 model=w04e live=1
// @target1 unit
// Combustion glow (blend 12): spb_rim_glow_layered without the layer-1 map, its mask unbiased.
#include "body_rim_glow.hlsli"
float4 sp_5fe4eb18f01e(VSOut i, MaterialPass p) {
    return spb_rim_glow_layered(i, p, float3(0.5668096542358398f, 0.18014469742774963f, 0.24680061638355255f),
                                float3(2.6015803813934326f, 2.6015803813934326f, 2.6015803813934326f), false, 0.0f);
}

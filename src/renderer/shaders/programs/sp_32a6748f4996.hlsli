// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=32a6748f4996 fn=sp_32a6748f4996
// @slots 17
// @oracle set=769197C789FD8E59 element=0 model=w04e live=1
// @target1 unit
// Combustion's outside glow (blend 12): spb_rim_glow_single.
#include "body_rim_glow.hlsli"
float4 sp_32a6748f4996(VSOut i, MaterialPass p) {
    return spb_rim_glow_single(i, p, float3(0.5668096542358398f, 0.03561443090438843f, 0.09387558698654175f),
                               float3(8.502144813537598f, 0.5342164635658264f, 1.4081337451934814f));
}

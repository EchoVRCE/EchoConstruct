// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=4174d7020a02 fn=sp_4174d7020a02
// @slots 18,19,17
// @oracle set=722F507DBC8565FB element=0 model=unlit live=1
// @target1 unit
// combustion distortion glow (ps_722F507DBC8565FB_e000_4174d7020a02.ll): spb_distort_glow.
#include "body_distort_glow.hlsli"
float4 sp_4174d7020a02(VSOut i, MaterialPass p) {
    return spb_distort_glow(i, p, float3(0.395032167f, 1.44534445f, 2.0f), float3(0.063815102f, 0.69408083f, 1.0f));
}

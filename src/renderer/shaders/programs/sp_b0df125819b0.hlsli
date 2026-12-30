// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=b0df125819b0 fn=sp_b0df125819b0
// @slots 27,28,26
// @oracle set=902D907820556763 element=0 model=unlit live=1
// @target1 unit
// 4174d7020a02's program on ps_902D907820556763_e000_b0df125819b0.ll (slots traced per sample site): same constants.
#include "body_distort_glow.hlsli"
float4 sp_b0df125819b0(VSOut i, MaterialPass p) {
    return spb_distort_glow(i, p, float3(0.395032167f, 1.44534445f, 2.0f), float3(0.063815102f, 0.69408083f, 1.0f));
}

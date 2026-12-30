// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=aac5a154ea56 fn=sp_aac5a154ea56
// @slots 18,19,17
// @oracle set=9950357DF650AA9D element=0 model=unlit live=1
// @target1 unit
// combustion distortion glow (ps_9950357DF650AA9D_e000_aac5a154ea56.ll): spb_distort_glow.
#include "body_distort_glow.hlsli"
float4 sp_aac5a154ea56(VSOut i, MaterialPass p) {
    return spb_distort_glow(i, p, float3(1.54671609f, 2.2688694f, 2.5f), float3(0.402146161f, 0.584599674f, 0.649999976f));
}

// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=5785f1554189 fn=sp_5785f1554189
// @slots 27,28,26
// @oracle set=EE7842D4A5D9CF77 element=0 model=unlit live=1
// @target1 unit
// aac5a154ea56's program on ps_EE7842D4A5D9CF77_e000_5785f1554189.ll (slots traced per sample site): same constants.
#include "body_distort_glow.hlsli"
float4 sp_5785f1554189(VSOut i, MaterialPass p) {
    return spb_distort_glow(i, p, float3(1.54671609f, 2.2688694f, 2.5f), float3(0.402146161f, 0.584599674f, 0.649999976f));
}

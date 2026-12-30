// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=5165afe7c41f fn=sp_5165afe7c41f
// @oracle set=5E8BDF66A7CD7DF1 element=0 model=w04e live=1
// @target1 unit
// 90959377e9ab's program on ps_5E8BDF66A7CD7DF1_e000_5165afe7c41f.ll (same slots): 8 -> 4.0, 0.0238095243 -> 0.0833333358.
#include "body_rim_glow.hlsli"
float4 sp_5165afe7c41f(VSOut i, MaterialPass p) {
    return spb_rim_glow_vtx(i, 4.0f, 0.0833333358f, true, float3(8.50214481f, 2.70217037f, 3.7020092f),
                            float3(1.70042896f, 0.540434122f, 0.740401864f));
}

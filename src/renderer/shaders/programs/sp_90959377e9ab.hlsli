// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=90959377e9ab fn=sp_90959377e9ab
// @oracle set=3C6D270A53EED9AB element=0 model=w04e live=1
// @target1 unit
// Dyson's dome pink rim glow (blend 12), spb_rim_glow_vtx faded out over 8-50 m.
#include "body_rim_glow.hlsli"
float4 sp_90959377e9ab(VSOut i, MaterialPass p) {
    return spb_rim_glow_vtx(i, 8.0f, 0.0238095243f, false, float3(8.50214481f, 2.70217037f, 3.7020092f),
                            float3(1.70042896f, 0.540434122f, 0.740401864f));
}

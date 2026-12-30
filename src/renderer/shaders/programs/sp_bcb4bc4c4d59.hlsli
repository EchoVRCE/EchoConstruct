// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=bcb4bc4c4d59 fn=sp_bcb4bc4c4d59
// @oracle set=D0A7A0D04E8142C1 element=0 model=w04e live=1
// @target1 unit
// Dyson's dome orange rim glow (blend 12), spb_rim_glow_vtx with the rim and glow faded out over 4-16 m. The stock's
// blue is x pow(0, 2.2) = 0.
#include "body_rim_glow.hlsli"
float4 sp_bcb4bc4c4d59(VSOut i, MaterialPass p) {
    return spb_rim_glow_vtx(i, 4.0f, 0.0833333358f, true, float3(11.2784166f, 2.80483174f, 0.0f),
                            float3(2.25568318f, 0.560966372f, 0.0f));
}

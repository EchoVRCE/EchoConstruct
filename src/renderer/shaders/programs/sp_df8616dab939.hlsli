// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=df8616dab939 fn=sp_df8616dab939
// @slots 19,16,17
// @oracle set=580DF99AB8931D21 element=0 model=w04e live=1
// @target1 unit
// Combustion's outside glow (blend 12): spb_rim_glow_layered, green-blue constants (red x pow(0, 2.2) = 0).
#include "body_rim_glow.hlsli"
float4 sp_df8616dab939(VSOut i, MaterialPass p) {
    return spb_rim_glow_layered(i, p, float3(0.0f, 0.5054319500923157f, 0.6120656132698059f),
                                float3(0.0f, 7.581479072570801f, 9.180984497070312f), true, 1.0f);
}

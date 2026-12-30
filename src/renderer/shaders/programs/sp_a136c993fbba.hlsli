// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=a136c993fbba fn=sp_a136c993fbba
// @oracle set=6061C8F584C7E743 element=0 model=w04e live=1
// @target1 unit
// Combustion's floor glass (blend 12), spb_rim_glow_vtx faded out over 8-50 m (ps_6061C8F584C7E743_e000_a136c993fbba.ll:397-508):
// the orange of bcb4bc4c4d59 with only the glow faded out. The stock's blue is x pow(0, 2.2) = 0.
#include "body_rim_glow.hlsli"
float4 sp_a136c993fbba(VSOut i, MaterialPass p) {
    return spb_rim_glow_vtx(i, 8.0f, 0.0238095243f, false, float3(11.2784166f, 2.80483174f, 0.0f),
                            float3(2.25568318f, 0.560966372f, 0.0f));
}

// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=9d9dd83946f6 fn=sp_9d9dd83946f6
// @slots 16,17,18
// @param 0 0 layer1_rim_tint_color
// @param 1 1 layer1_rim_tint_color
// @param 2 2 layer1_rim_tint_color
// @param 4 0 layer2_rim_tint_color
// @param 5 1 layer2_rim_tint_color
// @param 6 2 layer2_rim_tint_color
// @oracle set=5F11701DC36380F3 element=0 model=unlit live=1
// A division field: spb_w06u_rim_field, rims r^4.58 and r^6.882. (ps_5F11701DC36380F3_e000_9d9dd83946f6.ll:432-732)
#include "body_w06u.hlsli"
float4 sp_9d9dd83946f6(VSOut i, MaterialPass p) { return spb_w06u_rim_field(i, p, 1.0f, 4.57999992f, 6.88199997f); }

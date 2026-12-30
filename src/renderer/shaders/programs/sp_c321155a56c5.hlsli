// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=c321155a56c5 fn=sp_c321155a56c5
// @slots 17,16,15
// @param 0 0 k_emissive_scale
// @param 1 0 layer1_blend_mask_offset
// @param 2 0 layer1_emissive_intensity
// @oracle set=0676A740EBD2596B element=0 model=unlit live=1
// ps_0676A740EBD2596B_e000_c321155a56c5.ll: spb_unlit_rim2 with this variant's tints.
#include "body_unlit_rim2.hlsli"
float4 sp_c321155a56c5(VSOut i, MaterialPass p) {
    return spb_unlit_rim2(i, p, float3(10.0f, 2.38828373f, 6.73048878f), float3(50.0f, 0.758766413f, 31.9389458f), float3(0.891262889f, 0.0265487228f, 1.0f), float3(44.894001f, 0.681281149f, 28.6773415f));
}

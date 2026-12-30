// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=9d5586d83aae fn=sp_9d5586d83aae
// @slots 17,16,15
// @param 0 0 k_emissive_scale
// @param 1 0 layer1_blend_mask_offset
// @param 2 0 layer1_emissive_intensity
// @oracle set=CB32EDA55B851779 element=0 model=unlit live=1
// ps_CB32EDA55B851779_e000_9d5586d83aae.ll: spb_unlit_rim2 with this variant's tints.
#include "body_unlit_rim2.hlsli"
float4 sp_9d5586d83aae(VSOut i, MaterialPass p) {
    return spb_unlit_rim2(i, p, float3(2.30281043f, 10.0f, 1.53794658f), float3(11.5140524f, 50.0f, 7.68973303f), float3(0.23028104f, 1.0f, 0.153794661f), float3(10.3382368f, 44.894001f, 6.90445757f));
}

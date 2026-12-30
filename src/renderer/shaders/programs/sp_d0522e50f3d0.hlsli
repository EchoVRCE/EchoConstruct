// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=d0522e50f3d0 fn=sp_d0522e50f3d0
// @slots 17,16,15
// @param 0 0 k_emissive_scale
// @param 1 0 layer1_blend_mask_offset
// @param 2 0 layer1_emissive_intensity
// @oracle set=99646226881A42E5 element=0 model=unlit live=1
// ps_99646226881A42E5_e000_d0522e50f3d0.ll: spb_unlit_rim2 with this variant's tints.
#include "body_unlit_rim2.hlsli"
float4 sp_d0522e50f3d0(VSOut i, MaterialPass p) {
    return spb_unlit_rim2(i, p, float3(0.824143946f, 3.02125311f, 10.0f), float3(1.57756698f, 15.7881451f, 50.0f), float3(0.00552179106f, 0.219519913f, 1.0f), float3(6.11002159f, 15.2291098f, 44.894001f));
}

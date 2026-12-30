// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=7936e0ce4c09 fn=sp_7936e0ce4c09
// @slots 17,18,15,16
// @param 0 0 layer1_blend_mask_offset
// @param 1 0 layer2_blend_mask_offset
// @param 2 0 layer3_blend_mask_offset
// @oracle set=139D336DE8890D15 element=0 model=unlit live=1
#include "body_unlit_rim.hlsli"
// body 112a37bd12 (ps_139D336DE8890D15_e000_7936e0ce4c09.ll): four rim layers blended by BLEND.xyz, spb_rim_layers4.
float4 sp_7936e0ce4c09(VSOut i, MaterialPass p) {
    const float3 k0[4] = { float3(1.13361931f, 0.0712288618f, 0.187751174f), float3(2.0f, 0.202290088f, 0.0530974455f), float3(0.0484460406f, 0.688050628f, 0.952355981f), float3(2.0f, 0.0155020785f, 0.160438433f) };
    const float3 k1[4] = { float3(6.0f, 1.06064606f, 2.8917129f), float3(12.0f, 1.6682682f, 0.0271553472f), float3(0.0202430189f, 3.15809584f, 12.0f), float3(12.0f, 1.496889f, 2.370193f) };
    return spb_rim_layers4(i, p, k0, k1, float2(0.349000007f, 17.4309998f), float2(0.218999997f, 16.3990002f));
}

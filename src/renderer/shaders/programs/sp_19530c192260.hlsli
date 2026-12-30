// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=19530c192260 fn=sp_19530c192260
// @slots 14,15,12,13
// @param 0 0 layer1_blend_mask_offset
// @param 1 0 layer2_blend_mask_offset
// @param 2 0 layer3_blend_mask_offset
// @oracle set=FFE957E54F2337D9 element=0 model=unlit live=1
#include "body_unlit_rim.hlsli"
// G-UNLIT-LM-MP-1T body 8a0e38adef, a mesh list (lobby_b_combat) (ps_FFE957E54F2337D9_e000_19530c192260.ll): the crate glows, four rim layers blended by
// BLEND.xyz, spb_rim_layers4 with one rim (0.219, 16.399) for all four. k 0..3 = base, attackers, defenders, alert.
// Layers 1-3 are 7936e0ce4c09's; the body's PSs differ only in layer 0's constants, their slots and EYEIDX's row.
// LIGHTUV / LPIDX are in the input signature but never read, so the static, mesh-list and dynamic draws agree.
float4 sp_19530c192260(VSOut i, MaterialPass p) {
    const float3 k0[4] = { float3(0.0579823814f, 0.717307866f, 2.0f), float3(2.0f, 0.202290088f, 0.0530974455f), float3(0.0484460406f, 0.688050628f, 0.952355981f), float3(2.0f, 0.0155020785f, 0.160438433f) };
    const float3 k1[4] = { float3(0.119506329f, 2.58804202f, 6.0f), float3(12.0f, 1.6682682f, 0.0271553472f), float3(0.0202430189f, 3.15809584f, 12.0f), float3(12.0f, 1.496889f, 2.370193f) };
    const float2 rim = float2(0.218999997f, 16.3990002f);
    return spb_rim_layers4(i, p, k0, k1, rim, rim);
}

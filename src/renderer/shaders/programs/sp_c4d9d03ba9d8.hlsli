// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=c4d9d03ba9d8 fn=sp_c4d9d03ba9d8
// @slots 15,16,17,18
// @param 4 0 layer2_emissive_intensity
// @param 8 0 layer3_emissive_tint_color
// @param 9 1 layer3_emissive_tint_color
// @param 10 2 layer3_emissive_tint_color
// @param 11 3 layer3_emissive_tint_color
// @param 12 0 layer2_emissive_tint_color
// @param 13 1 layer2_emissive_tint_color
// @param 14 2 layer2_emissive_tint_color
// @param 15 3 layer2_emissive_tint_color
// @param 16 0 layer1_emissive_tint_color
// @param 17 1 layer1_emissive_tint_color
// @param 18 2 layer1_emissive_tint_color
// @param 20 0 layer0_emissive_tint_color
// @param 21 1 layer0_emissive_tint_color
// @param 22 2 layer0_emissive_tint_color
// @param 23 3 layer0_emissive_tint_color
// @oracle set=1895F119904C8271 element=0 model=unlit live=1
// a701cfce20e6's barrier on ps_1895F119904C8271_e000_c4d9d03ba9d8.ll with its own literals: layer 0 x 0.5, fading
// out over 0.5..6 m; layer 2 fading out over 0..9 m; layer 3 x 0.1 (body_w07_unlit.hlsli).
#include "body_w07_unlit.hlsli"
float4 sp_c4d9d03ba9d8(VSOut i, MaterialPass p) {
    return spb_w07_barrier_k(i, p, 0.5f, 0.181818187f, 0.5f, 0.0f, 0.111111112f, 0.100000001f);
}

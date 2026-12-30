// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=a701cfce20e6 fn=sp_a701cfce20e6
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
// @oracle set=CE624FC77C1C33F3 element=0 model=unlit live=1
// G-LIT-EXPO-MP-1T body 984fe2c243: a cover barrier's four distance-faded emissive layers (body_w07_unlit.hlsli).
#include "body_w07_unlit.hlsli"
float4 sp_a701cfce20e6(VSOut i, MaterialPass p) { return spb_w07_barrier(i, p); }

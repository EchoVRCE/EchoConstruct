// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=88d7738e9fe6 fn=sp_88d7738e9fe6
// @slots 22,24,21,23,29,30,31,32
// @param 0 0 layer2_emissive_intensity
// @param 4 0 layer2_emissive_tint_color
// @param 5 1 layer2_emissive_tint_color
// @param 6 2 layer2_emissive_tint_color
// @param 8 0 layer0_emissive_intensity
// @param 12 0 layer1_emissive_tint_color
// @param 13 1 layer1_emissive_tint_color
// @param 14 2 layer1_emissive_tint_color
// @param 16 0 layer1_emissive_intensity
// @param 17 0 layer3_blend_mask_offset
// @param 20 0 layer0_emissive_tint_color
// @param 21 1 layer0_emissive_tint_color
// @param 22 2 layer0_emissive_tint_color
// @oracle set=316117A653038BA3 element=0 model=dynlit3 live=1
// G-LIT-DECAL-LM-VOL-REFL-MP-3T, the payload's neon, mouth and headlight layers faded out by a noise mask:
// spw04b_light_layers on 818d1457b29b's skeleton. The decal loop folds to 0 with the preview's empty clusters.
// SV_Target1 (velocity) is not modelled.
#include "body_w04b_dynlit.hlsli"
float4 sp_88d7738e9fe6(VSOut i, MaterialPass p) { return spw04b_light_layers(i, p); }

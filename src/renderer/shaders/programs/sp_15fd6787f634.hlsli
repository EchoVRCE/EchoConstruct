// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=15fd6787f634 fn=sp_15fd6787f634
// @slots 22,23,21,24,20
// @param 0 0 layer2_blend_mask_offset
// @param 1 0 layer0_emissive_intensity
// @param 4 0 layer1_emissive_tint_color
// @param 5 1 layer1_emissive_tint_color
// @param 6 2 layer1_emissive_tint_color
// @param 8 0 layer1_emissive_intensity
// @param 12 0 layer0_emissive_tint_color
// @param 13 1 layer0_emissive_tint_color
// @param 14 2 layer0_emissive_tint_color
// @oracle set=2459C7FC55565805 element=0 model=dynlit3 live=1
// G-LIT-DECAL-LM-VOL-REFL-MP, a tinted colour map with two emissive layers faded out by a noise mask:
// spw04b_tinted_glow_layers on 88d7738e9fe6's skeleton. SV_Target1 (velocity) is not modelled.
#include "body_w04b_dynlit.hlsli"
float4 sp_15fd6787f634(VSOut i, MaterialPass p) { return spw04b_tinted_glow_layers(i, p); }

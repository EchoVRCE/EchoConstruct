// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=818d1457b29b fn=sp_818d1457b29b
// @slots 20,24,22,21,25,30
// @param 0 0 layer1_albedo_tint_color
// @param 1 1 layer1_albedo_tint_color
// @param 2 2 layer1_albedo_tint_color
// @param 4 0 layer2_emissive_intensity
// @param 8 0 layer2_rim_tint_color
// @param 9 1 layer2_rim_tint_color
// @param 10 2 layer2_rim_tint_color
// @param 12 0 layer2_emissive_tint_color
// @param 13 1 layer2_emissive_tint_color
// @param 14 2 layer2_emissive_tint_color
// @param 16 0 layer2_blend_mask_offset
// @param 17 0 layer2_rim_light_intensity
// @oracle set=0671E60DB708B349 element=0 model=dynlit3 live=1
// G-LIT-DECAL-LM-VOL-REFL-MP-2T (body 0a9ddb59dc), lobby_b_combat's dynamic meshes: spw04b_metal_rim_layers.
// The decal loop folds to 0 with the preview's empty clusters, as in a7835349a1de. SV_Target1 (velocity) is not modelled.
#include "body_w04b_dynlit.hlsli"
float4 sp_818d1457b29b(VSOut i, MaterialPass p) { return spw04b_metal_rim_layers(i, p); }

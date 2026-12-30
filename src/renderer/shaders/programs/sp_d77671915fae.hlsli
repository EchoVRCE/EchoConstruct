// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=d77671915fae fn=sp_d77671915fae
// @slots 20,18,21,19,23,24,29,30,31
// @param 0 0 layer1_albedo_tint_color
// @param 1 1 layer1_albedo_tint_color
// @param 2 2 layer1_albedo_tint_color
// @param 4 0 layer3_blend_mask_scale
// @param 5 0 layer3_emissive_intensity
// @param 6 0 layer2_emissive_intensity
// @param 7 0 layer2_blend_mask_scale
// @param 8 0 layer3_emissive_tint_color
// @param 9 1 layer3_emissive_tint_color
// @param 10 2 layer3_emissive_tint_color
// @param 12 0 layer2_emissive_tint_color
// @param 13 1 layer2_emissive_tint_color
// @param 14 2 layer2_emissive_tint_color
// @param 16 0 layer0_emissive_intensity
// @param 20 0 layer0_emissive_tint_color
// @param 21 1 layer0_emissive_tint_color
// @param 22 2 layer0_emissive_tint_color
// @oracle set=03F1BC7BDD2C4671 element=0 model=dynlit3 live=1
// G-LIT-LM-VOL-REFL-MP-2T (body 8ee12f6c42), the scout weapon: spd3_weapon_layers. SV_Target1 (velocity) is not modelled.
float4 sp_d77671915fae(VSOut i, MaterialPass p) { return spd3_weapon_layers(i, p); }

// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=a7835349a1de fn=sp_a7835349a1de
// @slots 23,24,21,22,29
// @param 0 0 layer1_blend_mask_offset
// @param 4 0 layer1_emissive_tint_color
// @param 5 1 layer1_emissive_tint_color
// @param 6 2 layer1_emissive_tint_color
// @param 8 0 layer1_emissive_intensity
// @oracle set=A9CA5CA9862D693D element=0 model=dynlit3 live=1
// G-LIT-DECAL-LM-VOL-REFL-MP-2T (body 48ee5fd1e0), the combat levels' tac-mod charge meter: spd3_composite_emissive_mask.
// The decal loop folds to 0 with the preview's empty clusters, as in 80c822dae49e. SV_Target1 (velocity) is not modelled.
float4 sp_a7835349a1de(VSOut i, MaterialPass p) { return spd3_composite_emissive_mask(i, p); }

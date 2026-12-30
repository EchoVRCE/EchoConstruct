// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=595214cc27e1 fn=sp_595214cc27e1
// @slots 23,24,18,25,22,19,20,21
// @param 0 0 layer1_albedo_tint_color
// @param 1 1 layer1_albedo_tint_color
// @param 2 2 layer1_albedo_tint_color
// @param 4 0 layer1_blend_mask_scale
// @param 5 0 layer3_blend_mask_scale
// @param 6 0 layer3_emissive_intensity
// @param 7 0 layer2_emissive_intensity
// @param 8 0 layer2_blend_mask_scale
// @param 12 0 layer3_emissive_tint_color
// @param 13 1 layer3_emissive_tint_color
// @param 14 2 layer3_emissive_tint_color
// @param 16 0 layer2_emissive_tint_color
// @param 17 1 layer2_emissive_tint_color
// @param 18 2 layer2_emissive_tint_color
// @param 20 0 layer0_emissive_intensity
// @param 24 0 layer0_emissive_tint_color
// @param 25 1 layer0_emissive_tint_color
// @param 26 2 layer0_emissive_tint_color
// @oracle set=85CCD97522FD5F2B element=0 model=vlit live=1
// G-LIT-LM-VOL-REFL-MP-2T, body ef40ea177b: the combat levels' layered dynamic mesh (lobby_b_combat, combustion), lit
// by its irradiance volume with lightmap AO (spb_vlit_layers3). Not modelled: the decal clusters, SV_Target1.
#include "body_volume_lit.hlsli"
float4 sp_595214cc27e1(VSOut i, MaterialPass p) { return spb_vlit_layers3(i, p); }

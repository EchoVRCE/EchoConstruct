// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=f99c0fd7b123 fn=sp_f99c0fd7b123
// @slots 20,21,19
// @param 0 0 layer1_albedo_tint_color
// @param 1 1 layer1_albedo_tint_color
// @param 2 2 layer1_albedo_tint_color
// @param 3 3 layer1_albedo_tint_color
// @param 4 0 layer1_emissive_tint_color
// @param 5 1 layer1_emissive_tint_color
// @param 6 2 layer1_emissive_tint_color
// @param 7 3 layer1_emissive_tint_color
// @param 8 0 layer1_blend_mask_voffset
// @oracle set=722FF391AF38DDD7 element=0 model=vlit_depth live=1
// G-LIT-LM-VOL-REFL-MP-1T, body a21d56a46d: a translucent volume-lit emissive with a soft-depth fade
// (spb_vlit_soft_1t). Not modelled: the decal clusters, SV_Target1.
#include "body_volume_lit.hlsli"
float4 sp_f99c0fd7b123(VSOut i, MaterialPass p) { return spb_vlit_soft_1t(i, p); }

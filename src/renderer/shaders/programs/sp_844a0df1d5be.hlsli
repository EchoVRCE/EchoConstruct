// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=844a0df1d5be fn=sp_844a0df1d5be
// @slots 21,20
// @param 0 0 layer1_blend_mask_offset
// @param 1 0 layer1_emissive_map_voffset
// @param 2 0 layer0_emissive_intensity
// @param 3 0 layer1_emissive_intensity
// @oracle set=5F73792EDF017B55 element=0 model=dynlit3 live=1
// G-LIT-DECAL-LM-VOL-REFL-MP-2T (body a6c28acea2), lobby_b_combat's dynamic screens: spw04b_scroll_screen.
// The decal loop folds to 0 with the preview's empty clusters, as in a7835349a1de. SV_Target1 (velocity) is not modelled.
#include "body_w04b_dynlit.hlsli"
float4 sp_844a0df1d5be(VSOut i, MaterialPass p) { return spw04b_scroll_screen(i, p); }

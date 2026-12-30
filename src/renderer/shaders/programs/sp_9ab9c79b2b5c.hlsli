// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=9ab9c79b2b5c fn=sp_9ab9c79b2b5c
// @slots 30,28,26,29,31
// @param 0 0 layer0_emissive_intensity
// @param 4 0 layer0_emissive_tint_color
// @param 5 1 layer0_emissive_tint_color
// @param 6 2 layer0_emissive_tint_color
// @oracle set=33B76B6F7F14EA2F element=0 model=static live=1
#include "body_lm_static_layers.hlsli"
// body 6ccf743a62 (ps_33B76B6F7F14EA2F_e000_9ab9c79b2b5c.ll): G-LIT-DECAL-LM-MP-2T, spb_lm_static_emissive_v2. The decal clusters
// stay empty in the oracle: the decal term and its edits to the surface are not checked.
float4 sp_9ab9c79b2b5c(VSOut i, MaterialPass p) { return spb_lm_static_emissive_v2(i, p); }

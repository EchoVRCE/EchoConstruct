// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=1f877d916f3c fn=sp_1f877d916f3c
// @slots 34,28,27,35,37,30,26,32,29,40
// @oracle set=F524BA08091D3DDD element=0 model=static live=1
#include "body_lm_static_layers.hlsli"
// body f4ad356829 (ps_F524BA08091D3DDD_e000_1f877d916f3c.ll): G-LIT-DECAL-LM-2T, spb_lm_static_blend2 with the mask at (u / 2, v / 8) and gain 1.33333337f.
// The decal clusters stay empty in the oracle: the decal term and its edits to the surface are not checked.
float4 sp_1f877d916f3c(VSOut i, MaterialPass p) { return spb_lm_static_blend2(i, p, float2(0.5f, 0.125f), 1.33333337f); }

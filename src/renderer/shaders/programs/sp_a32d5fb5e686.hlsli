// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=a32d5fb5e686 fn=sp_a32d5fb5e686
// @slots 29,28,34,30,36,32,27,26,31,37
// @oracle set=511DB87130717107 element=0 model=static live=1
#include "body_lm_static_layers.hlsli"
// body f4ad356829 (ps_511DB87130717107_e000_a32d5fb5e686.ll): G-LIT-DECAL-LM-2T, spb_lm_static_blend2 with the mask at (u, v / 4) and gain 1.35317993f.
// The decal clusters stay empty in the oracle: the decal term and its edits to the surface are not checked.
float4 sp_a32d5fb5e686(VSOut i, MaterialPass p) { return spb_lm_static_blend2(i, p, float2(1.0f, 0.25f), 1.35317993f); }

// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=0615d38f8d00 fn=sp_0615d38f8d00
// @slots 34,28,27,35,37,32,26,33,31,38
// @oracle set=21DCEB9FF8A2F9B3 element=0 model=static live=1
#include "body_lm_static_layers.hlsli"
// body f4ad356829 (ps_21DCEB9FF8A2F9B3_e000_0615d38f8d00.ll): G-LIT-DECAL-LM-2T, spb_lm_static_blend2 with the mask at (u, v / 4) and gain 1.35317993f.
// The decal clusters stay empty in the oracle: the decal term and its edits to the surface are not checked.
float4 sp_0615d38f8d00(VSOut i, MaterialPass p) { return spb_lm_static_blend2(i, p, float2(1.0f, 0.25f), 1.35317993f); }

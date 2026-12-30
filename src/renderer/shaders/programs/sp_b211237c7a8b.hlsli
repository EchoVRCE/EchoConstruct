// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=b211237c7a8b fn=sp_b211237c7a8b
// @slots 30,26,27,29,33,32
// @oracle set=1B20932AB7473E99 element=0 model=static live=1
#include "body_lm_static.hlsli"
// body a512b14e21 (ps_1B20932AB7473E99_e000_b211237c7a8b.ll): G-LIT-DECAL-LM-2T, spb_lm_static_albedo_detail. The decal clusters stay
// empty in the oracle: the decal term and its edits to the surface are not checked.
float4 sp_b211237c7a8b(VSOut i, MaterialPass p) { return spb_lm_static_albedo_detail(i, p); }

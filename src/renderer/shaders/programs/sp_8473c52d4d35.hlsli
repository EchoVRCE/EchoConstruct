// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=8473c52d4d35 fn=sp_8473c52d4d35
// @slots 27,30,28,26,32,31
// @oracle set=011B367228991579 element=0 model=static live=1
#include "body_lm_static.hlsli"
// body a512b14e21 (ps_011B367228991579_e000_8473c52d4d35.ll): G-LIT-DECAL-LM-2T, spb_lm_static_albedo_detail. The decal clusters stay
// empty in the oracle: the decal term and its edits to the surface are not checked.
float4 sp_8473c52d4d35(VSOut i, MaterialPass p) { return spb_lm_static_albedo_detail(i, p); }

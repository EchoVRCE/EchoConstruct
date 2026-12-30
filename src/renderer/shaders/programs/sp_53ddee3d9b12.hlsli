// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=53ddee3d9b12 fn=sp_53ddee3d9b12
// @slots 28,30,26,29,31,34,35
// @oracle set=A6B79901622E05D7 element=0 model=static live=1
#include "body_lm_static_layers.hlsli"
// body 888222f58b (ps_A6B79901622E05D7_e000_53ddee3d9b12.ll): G-LIT-DECAL-LM-2T, spb_lm_static_layers3. The decal clusters stay
// empty in the oracle: the decal term and its edits to the surface are not checked.
float4 sp_53ddee3d9b12(VSOut i, MaterialPass p) { return spb_lm_static_layers3(i, p); }

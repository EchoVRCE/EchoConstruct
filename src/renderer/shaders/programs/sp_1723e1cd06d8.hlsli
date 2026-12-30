// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=1723e1cd06d8 fn=sp_1723e1cd06d8
// @slots 21,20,22,18,26,23
// @oracle set=91F1F9D531755E33 element=0 model=static live=1
// @target1 computed
// Dyson's lightmapped glass (GLASS3 family C, ps_91F1F9D531755E33_e000_1723e1cd06d8.ll): spb_lm_static_glass with
// kd = diffuse x 0.2104, a back transmittance of 0.1079, and separate back and behind maps.
#include "body_lm_static_glass.hlsli"
float4 sp_1723e1cd06d8(VSOut i, MaterialPass p) { return spb_lm_static_glass(i, p, 0.210402831f, 0.107907042f, 1.0f, 1.0f); }

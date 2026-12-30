// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=ce99d9ffe28e fn=sp_ce99d9ffe28e
// @slots 21,22,20,18,25,25
// @oracle set=3C160E80A3FDCCC9 element=0 model=static live=1
// @target1 computed
// Combustion's lightmapped glass (GLASS3 family C, ps_3C160E80A3FDCCC9_e000_ce99d9ffe28e.ll): spb_lm_static_glass with
// kd = diffuse x 0.2184, a back transmittance of 0.09995 x the behind map.
#include "body_lm_static_glass.hlsli"
float4 sp_ce99d9ffe28e(VSOut i, MaterialPass p) { return spb_lm_static_glass(i, p, 0.218360573f, 0.0999493003f, 1.0f, 1.0f); }

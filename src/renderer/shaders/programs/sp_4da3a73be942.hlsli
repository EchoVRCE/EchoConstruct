// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=4da3a73be942 fn=sp_4da3a73be942
// @slots 30,31,29,27,34,34
// @oracle set=89B687B6C4FCC147 element=0 model=static live=1
// @target1 computed
// Combustion's (8 uses; LPIDX in place of reflectioncb) lightmapped glass (GLASS3 family C, ps_89B687B6C4FCC147_e000_4da3a73be942.ll): spb_lm_static_glass with
// kd = diffuse x 0.2184, a back transmittance of 0.09995 x the behind map.
#include "body_lm_static_glass.hlsli"
float4 sp_4da3a73be942(VSOut i, MaterialPass p) { return spb_lm_static_glass(i, p, 0.218360573f, 0.0999493003f, 1.0f, 1.0f); }

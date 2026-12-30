// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=158f76c8dc56 fn=sp_158f76c8dc56
// @slots 27,28,25,26,32,29
// @oracle set=988956CF25550967 element=0 model=static live=1
// @target1 computed
// Dyson's lightmapped glass (GLASS3 family B, ps_988956CF25550967_e000_158f76c8dc56.ll): spb_lm_static_glass_dl with
// kd = diffuse x 0.2104, a back transmittance of 0.1079 and the behind map x 0.8240.
#include "body_lm_static_glass.hlsli"
float4 sp_158f76c8dc56(VSOut i, MaterialPass p) { return spb_lm_static_glass_dl(i, p, 0.210402831f, 0.107907042f, 0.823964894f); }

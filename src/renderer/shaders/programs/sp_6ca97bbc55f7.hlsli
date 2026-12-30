// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=6ca97bbc55f7 fn=sp_6ca97bbc55f7
// @slots 22,21,18,20,25,25
// @oracle set=2C39B512607AD2BD element=0 model=static live=1
// @target1 computed
// Fission's lightmapped glass (GLASS3 family C, ps_2C39B512607AD2BD_e000_6ca97bbc55f7.ll): spb_lm_static_glass with
// kd = diffuse x 0.2184, a back transmittance of 0.09995 x the behind map x 0.2084.
#include "body_lm_static_glass.hlsli"
float4 sp_6ca97bbc55f7(VSOut i, MaterialPass p) { return spb_lm_static_glass(i, p, 0.218360573f, 0.0999493003f, 0.20835954f, 1.0f); }

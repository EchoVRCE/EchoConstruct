// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=f40e12b1cd70 fn=sp_f40e12b1cd70
// @slots 21,20,18,19,25,25
// @oracle set=6CBBA3FD79A16E79 element=0 model=static live=1
// @target1 computed
// Gauss's lightmapped glass (GLASS3 family C, ps_6CBBA3FD79A16E79_e000_f40e12b1cd70.ll): spb_lm_static_glass with
// kd = diffuse x 0.2196, a back transmittance of 0.09868 x the behind map x 0.2084, and the behind map x 0.7161.
#include "body_lm_static_glass.hlsli"
float4 sp_f40e12b1cd70(VSOut i, MaterialPass p) { return spb_lm_static_glass(i, p, 0.219633818f, 0.0986760631f, 0.20835954f, 0.716105878f); }

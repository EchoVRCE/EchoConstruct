// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=7b863a7b62e0 fn=sp_7b863a7b62e0
// @slots 17,18
// @oracle set=9671981B2AFEB7CD element=0 model=unlit live=1
// @target1 unit
#include "body_w06u.hlsli"
// G-UNLIT-2T body ea874e2296 (ps_9671981B2AFEB7CD_e000_7b863a7b62e0.ll): k 0 = the emissive (slot 17), k 1 = the colour map (slot 18).
float4 sp_7b863a7b62e0(VSOut i, MaterialPass p) { return spb_w06u_splash(i, p, float3(0.212952361f, 0.273996472f, 0.302741796f)); }

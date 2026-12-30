// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=8e1b37b2e3ae fn=sp_8e1b37b2e3ae
// @slots 23,24
// @oracle set=512CBEF56FC3A8F5 element=0 model=unlit live=1
// @target1 unit
#include "body_w06u.hlsli"
// 7b863a7b62e0's program on ps_512CBEF56FC3A8F5_e000_8e1b37b2e3ae.ll (slots traced per sample site): same constants.
float4 sp_8e1b37b2e3ae(VSOut i, MaterialPass p) { return spb_w06u_splash(i, p, float3(0.212952361f, 0.273996472f, 0.302741796f)); }

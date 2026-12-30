// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=f0df75fcb035 fn=sp_f0df75fcb035
// @slots 15
// @param 0 0 layer0_flipbook_offset
// @oracle set=8925356D72DA185F element=0 model=unlit live=1
// A 78-frame alpha flipbook: spb_w06u_flipbook78. (ps_8925356D72DA185F_e000_f0df75fcb035.ll:358-424)
#include "body_w06u.hlsli"
float4 sp_f0df75fcb035(VSOut i, MaterialPass p) { return spb_w06u_flipbook78(i, p, float3(0.349999994f, 0.0517993495f, 0.104178578f)); }

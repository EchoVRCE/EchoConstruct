// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=f769a72229d7 fn=sp_f769a72229d7
// @oracle set=302FE5FB3341D111 element=0 model=unlit live=1
// A grey view rim: spb_w06u_view_rim. (ps_302FE5FB3341D111_e000_f769a72229d7.ll:138-185)
#include "body_w06u.hlsli"
float4 sp_f769a72229d7(VSOut i, MaterialPass p) { return spb_w06u_view_rim(i); }

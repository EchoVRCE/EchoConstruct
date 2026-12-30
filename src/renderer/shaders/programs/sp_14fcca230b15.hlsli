// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=14fcca230b15 fn=sp_14fcca230b15
// @slots 22,21,20,23,25,28,29
// @oracle set=0535477398DB8617 element=0 model=dynlit3 live=1
#include "body_w04d_volume_static.hlsli"
// 8cf8d2d75536's program on ps_0535477398DB8617_e000_14fcca230b15.ll (slots traced per sample site): 1 -> 1, 0.234895214 -> 0.234895214, 0.383774906 -> 0.383774906.
float4 sp_14fcca230b15(VSOut i, MaterialPass p) { return spb_w04d_vol_layer_glow(i, p, true, float3(1.0f, 0.234895214f, 0.383774906f)); }

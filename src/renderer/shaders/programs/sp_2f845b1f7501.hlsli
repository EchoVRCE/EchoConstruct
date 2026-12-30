// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=2f845b1f7501 fn=sp_2f845b1f7501
// @slots 21,24,20,22,25,28,29
// @oracle set=CE9D79F3798E5095 element=0 model=dynlit3 live=1
#include "body_w04d_volume_static.hlsli"
// 8cf8d2d75536's program on ps_CE9D79F3798E5095_e000_2f845b1f7501.ll (slots traced per sample site): 1 -> 0.5, 0.234895214 -> 0.0934943929, 0.383774906 -> 0.
float4 sp_2f845b1f7501(VSOut i, MaterialPass p) { return spb_w04d_vol_layer_glow(i, p, true, float3(0.5f, 0.0934943929f, 0.0f)); }

// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=e7df4fb2bee2 fn=sp_e7df4fb2bee2
// @slots 29,32,33,30,34,36,37
// @oracle set=3A9351CE86104FF1 element=0 model=dynlit3 live=1
#include "body_w04d_volume_static.hlsli"
// 8cf8d2d75536's program on ps_3A9351CE86104FF1_e000_e7df4fb2bee2.ll (slots traced per sample site): 1 -> 0.0891932845, 0.234895214 -> 1, 0.383774906 -> 1.
float4 sp_e7df4fb2bee2(VSOut i, MaterialPass p) { return spb_w04d_vol_static_layer_glow(i, p, float3(0.0891932845f, 1.0f, 1.0f)); }

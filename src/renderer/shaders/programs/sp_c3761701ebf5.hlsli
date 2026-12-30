// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=c3761701ebf5 fn=sp_c3761701ebf5
// @slots 21,24,20,22,25,27,28
// @oracle set=8A82AE69B8525A71 element=0 model=dynlit3 live=1
#include "body_w04d_volume_static.hlsli"
// 8cf8d2d75536's program on ps_8A82AE69B8525A71_e000_c3761701ebf5.ll (slots traced per sample site): 1 -> 0.0891932845, 0.234895214 -> 1, 0.383774906 -> 1.
float4 sp_c3761701ebf5(VSOut i, MaterialPass p) { return spb_w04d_vol_layer_glow(i, p, true, float3(0.0891932845f, 1.0f, 1.0f)); }

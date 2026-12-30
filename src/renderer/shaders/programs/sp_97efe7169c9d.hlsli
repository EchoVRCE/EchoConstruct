// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=97efe7169c9d fn=sp_97efe7169c9d
// @slots 22,20,23,21,25,27,29
// @oracle set=07D820EDEAFFA6D1 element=0 model=dynlit3 live=1
#include "body_w04d_volume_static.hlsli"
// 8cf8d2d75536's program on ps_07D820EDEAFFA6D1_e000_97efe7169c9d.ll (slots traced per sample site): 1 -> 0.0891932845, 0.234895214 -> 1, 0.383774906 -> 1.
float4 sp_97efe7169c9d(VSOut i, MaterialPass p) { return spb_w04d_vol_layer_glow(i, p, true, float3(0.0891932845f, 1.0f, 1.0f)); }

// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=d0398df39c83 fn=sp_d0398df39c83
// @slots 24,21,22,23,25,28,29
// @oracle set=173E460A7696ACDB element=0 model=dynlit3 live=1
#include "body_w04d_volume_static.hlsli"
// 8cf8d2d75536's program on ps_173E460A7696ACDB_e000_d0398df39c83.ll (slots traced per sample site): 1 -> 1, 0.234895214 -> 0.186988786, 0.383774906 -> 0.
float4 sp_d0398df39c83(VSOut i, MaterialPass p) { return spb_w04d_vol_layer_glow(i, p, true, float3(1.0f, 0.186988786f, 0.0f)); }

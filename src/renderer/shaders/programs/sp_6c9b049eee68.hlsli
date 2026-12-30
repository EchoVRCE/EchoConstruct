// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=6c9b049eee68 fn=sp_6c9b049eee68
// @slots 24,20,21,23,25,27,28
// @oracle set=C6496DA7AB40E007 element=0 model=dynlit3 live=1
#include "body_w04d_volume_static.hlsli"
// 8cf8d2d75536's program on ps_C6496DA7AB40E007_e000_6c9b049eee68.ll (slots traced per sample site): 1 -> 0.045759201, 0.234895214 -> 0.350584388, 0.383774906 -> 0.361336112.
float4 sp_6c9b049eee68(VSOut i, MaterialPass p) { return spb_w04d_vol_layer_glow(i, p, true, float3(0.045759201f, 0.350584388f, 0.361336112f)); }

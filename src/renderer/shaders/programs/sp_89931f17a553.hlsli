// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=89931f17a553 fn=sp_89931f17a553
// @slots 23,22,28,24,30,26,21,20,25,31
// @oracle set=F0E566A10400E5CF element=0 model=dynlit3 live=1
// 2825476a25aa's program on ps_F0E566A10400E5CF_e000_89931f17a553.ll (slots traced per sample site): 0.310000002 -> 0.0, 1.53846157 -> 1.35317993.
#include "body_layer_surfaces.hlsli"
float4 sp_89931f17a553(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    return spd3_volume_lit(i, f, spb_blend2_surface(i, p, f, float2(1.0f, 0.25f), 0.0f, 1.35317993f), float3(0.0f, 0.0f, 0.0f));
}

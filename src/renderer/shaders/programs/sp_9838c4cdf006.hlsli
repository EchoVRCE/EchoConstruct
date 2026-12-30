// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=9838c4cdf006 fn=sp_9838c4cdf006
// @slots 28,26,23,29,31,25,27,22,24,34
// @oracle set=0EC25951622D33EB element=0 model=dynlit3 live=1
// 0e9656122a4b's program on ps_0EC25951622D33EB_e000_9838c4cdf006.ll (slots traced per sample site): mask uv scale (1, 0.25) -> (0.5, 0.125) (:824, :838), 0.310000002 -> 0.0, 1.53846157 -> 1.33333337.
#include "body_layer_surfaces.hlsli"
float4 sp_9838c4cdf006(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    return spd3_volume_lit(i, f, spb_blend2_surface(i, p, f, float2(0.5f, 0.125f), 0.0f, 1.33333337f), float3(0.0f, 0.0f, 0.0f));
}

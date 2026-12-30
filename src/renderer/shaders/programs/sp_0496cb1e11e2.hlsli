// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=0496cb1e11e2 fn=sp_0496cb1e11e2
// @slots 28,22,21,29,31,24,20,26,23,34
// @oracle set=CA514FE88AA8AA91 element=0 model=dynlit3 live=1
// 80fce95d71a6's program on ps_CA514FE88AA8AA91_e000_0496cb1e11e2.ll (slots traced per sample site): mask uv scale (1, 0.25) -> (0.5, 0.125) (:824, :838), 0.310000002 -> 0.0, 1.53846157 -> 1.33333337.
#include "body_layer_surfaces.hlsli"
float4 sp_0496cb1e11e2(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    return spd3_volume_lit(i, f, spb_blend2_surface(i, p, f, float2(0.5f, 0.125f), 0.0f, 1.33333337f), float3(0.0f, 0.0f, 0.0f));
}

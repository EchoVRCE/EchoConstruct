// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=46287cae1fbb fn=sp_46287cae1fbb
// @slots 37,35,32,38,40,34,36,31,33,43
// @oracle set=5126C7405E8F5E79 element=0 model=volume_static live=1
// 57622c211db8's program on ps_5126C7405E8F5E79_e000_46287cae1fbb.ll (slots traced per sample site): mask uv scale (1, 0.25) -> (0.5, 0.125) (:824, :838), 0.310000002 -> 0.0, 1.53846157 -> 1.33333337.
#include "body_layer_surfaces.hlsli"
float4 sp_46287cae1fbb(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    return sps_vol_static_lit(i, f, spb_blend2_surface(i, p, f, float2(0.5f, 0.125f), 0.0f, 1.33333337f));
}

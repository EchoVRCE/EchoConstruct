// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=a49ed31e9b13 fn=sp_a49ed31e9b13
// @slots 27,21,28,26,30,22,25,29,23,34,35,37
// @oracle set=5192943CFE52EE9D element=0 model=dynlit3 live=1
// 4f156375597d's program on ps_5192943CFE52EE9D_e000_a49ed31e9b13.ll (slots traced per sample site): mask scale (1, 0.25) -> (0.5, 0.125), 0.310000002 -> 0, 1.53846157 -> 1.33333337.
#include "body_layer_surfaces.hlsli"
float4 sp_a49ed31e9b13(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    float w2;
    const BplSurface s = spb_blend3_surface(i, p, f, float2(0.5f, 0.125f), 0.0f, 1.33333337f, w2);
    const float fade = (1.0f - saturate((f.dist - 30.0f) * 0.200000003f)) * saturate((f.dist - 2.0f) * 0.333333343f);
    const float3 glow = fade * float3(1.0f, 0.234895214f, 0.383774906f) * w2;
    return float4(spd3_volume_radiance_instance(i, f, s, glow, true), 1.0f);
}

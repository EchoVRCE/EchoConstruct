// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=5c9722cf9c27 fn=sp_5c9722cf9c27
// @slots 35,29,31,36,39,34,30,32,33,42,43,44
// @oracle set=3E273208F3D33DFD element=0 model=dynlit3 live=1
// 4f156375597d's program on ps_3E273208F3D33DFD_e000_5c9722cf9c27.ll (slots traced per sample site): the layer-1
// mask at (u / 2, v / 8), not raised, gain 1 / 0.75 (:967, :1079), and the glow (1, 0.187, 0^2.2 = 0) (:1063-1076).
#include "body_layer_surfaces.hlsli"
float4 sp_5c9722cf9c27(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    float w2;
    const BplSurface s = spb_blend3_surface(i, p, f, float2(0.5f, 0.125f), 0.0f, 1.33333337f, w2);
    const float fade = (1.0f - saturate((f.dist - 30.0f) * 0.200000003f)) * saturate((f.dist - 2.0f) * 0.333333343f);
    const float3 glow = fade * float3(1.0f, 0.186988786f, 0.0f) * w2;
    return float4(spd3_volume_radiance_with(i, f, s, glow, RT_LIGHTS_STATIC, i.lpidx >> 16, false), 1.0f);
}

// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=4e52222ca7d4 fn=sp_4e52222ca7d4
// @slots 26,20,22,27,30,25,21,23,24,33,34,35
// @oracle set=18B5BC5558AC8D4D element=0 model=dynlit3 live=1
// a49ed31e9b13's program on ps_18B5BC5558AC8D4D_e000_4e52222ca7d4.ll (slots traced per sample site): same constants.
#include "body_layer_surfaces.hlsli"
float4 sp_4e52222ca7d4(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    float w2;
    const BplSurface s = spb_blend3_surface(i, p, f, float2(0.5f, 0.125f), 0.0f, 1.33333337f, w2);
    const float fade = (1.0f - saturate((f.dist - 30.0f) * 0.200000003f)) * saturate((f.dist - 2.0f) * 0.333333343f);
    const float3 glow = fade * float3(1.0f, 0.186988786f, 0.0f) * w2;
    return float4(spd3_volume_radiance_instance(i, f, s, glow, true), 1.0f);
}

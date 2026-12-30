// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=16bdf855db43 fn=sp_16bdf855db43
// @slots 24,23,26,25,30,28,29,20,27,33,34,35
// @oracle set=6602DDDDE4FFC04F element=0 model=dynlit3 live=1
// a49ed31e9b13's program on ps_6602DDDDE4FFC04F_e000_16bdf855db43.ll (slots traced per sample site): same constants.
#include "body_layer_surfaces.hlsli"
float4 sp_16bdf855db43(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    float w2;
    const BplSurface s = spb_blend3_surface(i, p, f, float2(0.5f, 0.125f), 0.0f, 1.33333337f, w2);
    const float fade = (1.0f - saturate((f.dist - 30.0f) * 0.200000003f)) * saturate((f.dist - 2.0f) * 0.333333343f);
    const float3 glow = fade * float3(0.0915184021f, 0.701168776f, 0.722672224f) * w2;
    return float4(spd3_volume_radiance_instance(i, f, s, glow, true), 1.0f);
}

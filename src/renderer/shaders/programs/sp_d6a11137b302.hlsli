// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=d6a11137b302 fn=sp_d6a11137b302
// @slots 20,29,27,21,31,23,26,24,22,32,35,36
// @oracle set=234765EA62F47607 element=0 model=dynlit3 live=1
// 4f156375597d's program on ps_234765EA62F47607_e000_d6a11137b302.ll (slots traced per sample site): same constants.
#include "body_layer_surfaces.hlsli"
float4 sp_d6a11137b302(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    float w2;
    const BplSurface s = spb_blend3_surface(i, p, f, float2(1.0f, 0.25f), 0.310000002f, 1.53846157f, w2);
    const float fade = (1.0f - saturate((f.dist - 30.0f) * 0.200000003f)) * saturate((f.dist - 2.0f) * 0.333333343f);
    const float3 glow = fade * float3(1.0f, 0.234895214f, 0.383774906f) * w2;
    return float4(spd3_volume_radiance_instance(i, f, s, glow, true), 1.0f);
}

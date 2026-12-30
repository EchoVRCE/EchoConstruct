// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=4f156375597d fn=sp_4f156375597d
// @slots 29,38,36,30,40,32,35,33,31,41,44,45
// @oracle set=1CD319976882F6AD element=0 model=dynlit3 live=1
// G-LIT-DECAL-LM-VOL-2T body 8066e098d3 on static instances: spl3_lm_static_blend3's three layers with abc8d2e10e's
// layer-1 mask (at (u, v / 4), raised by 0.31, gain 1 / 0.65; :825-1060) and the glow (1, 0.235, 0.384) faded in over
// 2-5 m and out over 30-35 m (:487-496, 543-545), lit as W04d's static-volume bodies are (spb_w04d_vol_static_layer).
// Slots traced per sample site. The decal clusters stay empty in the oracle; not modelled: SV_Target1.
#include "body_layer_surfaces.hlsli"
float4 sp_4f156375597d(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    float w2;
    const BplSurface s = spb_blend3_surface(i, p, f, float2(1.0f, 0.25f), 0.310000002f, 1.53846157f, w2);
    const float fade = (1.0f - saturate((f.dist - 30.0f) * 0.200000003f)) * saturate((f.dist - 2.0f) * 0.333333343f);
    const float3 glow = fade * float3(1.0f, 0.234895214f, 0.383774906f) * w2;
    return float4(spd3_volume_radiance_with(i, f, s, glow, RT_LIGHTS_STATIC, i.lpidx >> 16, false), 1.0f);
}

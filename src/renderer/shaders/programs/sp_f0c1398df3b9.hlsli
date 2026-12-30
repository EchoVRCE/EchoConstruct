// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=f0c1398df3b9 fn=sp_f0c1398df3b9
// @slots 16,17
// @param 0 0 layer1_blend_mask_offset
// @oracle set=231CB27EDD89470D element=0 model=unlit live=1
// The rails core (ps_231CB27EDD89470D_e000_f0c1398df3b9.ll:431-656): spb_w06u_rails with both layers gradient.rgb x
// k x wave.rgb, gradient at uv / 2, wave at uv scrolled by time; alpha sat(gradient.a)^2.2 x sat(wave.a)^2.2.
#include "body_w06u.hlsli"
float4 sp_f0c1398df3b9(VSOut i, MaterialPass p) {
    const float4 g = bp_tex(p, 1u, i.uv * 0.5f);
    const float4 w = bp_tex(p, 0u, i.uv - shader_time * float2(0.649999976f, 2.84124013e-08f));
    return spb_w06u_rails(i, p, g.rgb * float3(9.02273273f, 1.66826820f, 3.84457207f) * w.rgb,
                          g.rgb * float3(0.634098887f, 5.17608404f, 8.67206669f) * w.rgb, bpu_pow22(g.a) * bpu_pow22(w.a));
}

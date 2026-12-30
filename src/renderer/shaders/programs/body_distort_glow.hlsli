// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// Shared body of combustion's distortion glows 722F507DBC8565FB and 9950357DF650AA9D (ps_*_e000_4174d7020a02.ll and
// _aac5a154ea56.ll, identical but for six gains). k 0 is a noise map at UV that displaces UV by a ping-pong amplitude
// 0.35 + 0.4 tri(0.35 t + 0.5); k 1 is sampled at UV, k 2 at the displaced UV scrolled by (4.371e-8 t, 0.5 t), t = k_time0_x.
// rgb = k2.rgb * g2 * sat(BLEND.x) + k1.rgb * g1, alpha = sat(BLEND.x) sat(k2.a^2.2) + sat(k1.a^2.2), then the perframe fog
// at the eye distance. SV_Target1 = sat(1 + sat(BLEND.x)) = 1.
#ifndef SPB_DISTORT_GLOW
#define SPB_DISTORT_GLOW

float4 spb_distort_glow(VSOut i, MaterialPass p, float3 g1, float3 g2) {
    const float3 d = camera_pos - i.world;
    const float dist = sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
    const float2 n = bp_tex(p, 0u, i.uv).xy;
    const float s = shader_time * 0.349999994f + 0.5f;
    const float f = frac(s);
    const float amp = (floor(fmod(s, 2.0f)) * (f * -2.0f + 1.0f) + f) * 0.400000006f + 0.349999994f;
    const float2 uv = float2(amp * (n.x * 2.0f + -1.0f) + i.uv.x, amp * (n.y * 2.0f + -1.0f) + i.uv.y);
    const float4 e1 = bp_tex(p, 1u, i.uv);
    const float4 e2 = bp_tex(p, 2u, float2(uv.x - shader_time * 4.37113883e-08f, uv.y - shader_time * 0.5f));
    const float b = saturate(i.blend.x);
    const float a = b * saturate(bpu_pow22(e2.w)) + saturate(bpu_pow22(e1.w));
    const float3 c = e2.rgb * g2 * b + e1.rgb * g1;
    return bpu_out(bpl_perframe_fog(bp_emissive(c), dist, i.world.y), a);
}

#endif

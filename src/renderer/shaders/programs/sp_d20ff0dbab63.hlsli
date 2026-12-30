// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=d20ff0dbab63 fn=sp_d20ff0dbab63
// @slots 26,24,25,31,29
// @param 133 0 layer1.rimlighting.tint
// @param 134 1 layer1.rimlighting.tint
// @param 135 2 layer1.rimlighting.tint
// @param 136 0 layer1.rimlighting.intensity
// @param 137 0 layer1.rimlighting.invert
// @param 138 0 layer1.rimlighting.falloff
// @param 142 0 layer1.rimlighting.fade.nearstart
// @param 143 0 layer1.rimlighting.fade.nearend
// @param 153 0 layer1.rimlighting.uvtransform.uscale
// @param 154 0 layer1.rimlighting.uvtransform.vscale
// @param 155 0 layer1.rimlighting.uvtransform.uoffset
// @param 156 0 layer1.rimlighting.uvtransform.voffset
// @param 158 0 layer1.rimlighting.uvtransform.scrollspeed
// @param 165 0 layer1.rimlighting.uvtransform2.uscale
// @param 166 0 layer1.rimlighting.uvtransform2.vscale
// @param 167 0 layer1.rimlighting.uvtransform2.uoffset
// @param 168 0 layer1.rimlighting.uvtransform2.voffset
// @param 170 0 layer1.rimlighting.uvtransform2.scrollspeed
// @param 195 0 layer1.flowmap.offset
// @param 208 0 layer1.flowmap.progressionspeed
// @param 209 0 layer1.flowmap.progressionscale
// @param 213 0 layer1.layerblend.blendfade
// @param 229 0 layer1.layerblend.blendweightscale
// @param 230 0 layer1.layerblend.blendweightoffset
// @param 236 0 layer1.layerblend.emissiveblendfactor
// @param 253 0 layer2.rimlighting.tint
// @param 254 1 layer2.rimlighting.tint
// @param 255 2 layer2.rimlighting.tint
// @param 256 0 layer2.rimlighting.intensity
// @param 257 0 layer2.rimlighting.invert
// @param 258 0 layer2.rimlighting.falloff
// @param 262 0 layer2.rimlighting.fade.nearstart
// @param 263 0 layer2.rimlighting.fade.nearend
// @param 273 0 layer2.rimlighting.uvtransform.uscale
// @param 274 0 layer2.rimlighting.uvtransform.vscale
// @param 275 0 layer2.rimlighting.uvtransform.uoffset
// @param 276 0 layer2.rimlighting.uvtransform.voffset
// @param 278 0 layer2.rimlighting.uvtransform.scrollspeed
// @param 315 0 layer2.flowmap.offset
// @param 328 0 layer2.flowmap.progressionspeed
// @param 329 0 layer2.flowmap.progressionscale
// @param 333 0 layer2.layerblend.blendfade
// @param 349 0 layer2.layerblend.blendweightscale
// @param 350 0 layer2.layerblend.blendweightoffset
// @param 356 0 layer2.layerblend.emissiveblendfactor
// @param 376 0 emissivescale
// @oracle set=15452003B5EDFAB6 element=8 model=sgfwd live=1
// Two flow-mapped rim-light layers (ps_15452003B5EDFAB6_e008_d20ff0dbab63.ll :1114-1422), then emissivescale and the
// perframe fog; alpha 1. Each layer's flow map (valid x 2 x rg - 1) displaces UV by two phases, frac(t x
// progressionspeed + offset) and that + 0.5, each x progressionscale; the two taps cross-fade by 2 |0.5 - phase|, and
// only the first tap is x valid. Layer 1 = its rim map (k 1, at rimlighting.uvtransform) x tint x its second map (k 2,
// at uvtransform2, scrolled at 89.1 degrees) x the near fade x intensity x rim, weighted by its layer blend (BLEND.x)
// and by 1 - layer 2's (BLEND.y); layer 2 = its rim map (k 4) x tint x near fade x intensity x rim x its blend.
// rim = sat(1 - v.n), inverted under rimlighting.invert, to the power falloff.
#include "body_sgfwd.hlsli"

float spd20_rim(MaterialPass p, uint invert_dword, uint falloff_dword, float ndv) {
    const float r = asuint(spb_sg(p, invert_dword)) != 0u ? 1.0f - ndv : ndv;
    return exp2(log2(r) * spb_sg(p, falloff_dword));
}

float4 sp_d20ff0dbab63(VSOut i, MaterialPass p) {
    const float slice = float(i.arraytexidx);
    const float valid = uint(slice) != 0xFFFFFFFFu ? 1.0f : 0.0f;
    const float3 to_eye = camera_pos - i.world;
    const float d = sqrt(dot(to_eye, to_eye));
    const float ndv = saturate(1.0f - dot(to_eye / d, normalize(i.normal)));

    const float2 flow1 = valid * 2.0f * bp_tex_array(p, 0u, i.uv, slice).rg - 1.0f;
    const float phase1 = shader_time * spb_sg(p, 208u) + spb_sg(p, 195u);
    const float2 uv1a = flow1 * (frac(phase1) * spb_sg(p, 209u)) + i.uv;
    const float2 uv1b = flow1 * (frac(phase1 + 0.5f) * spb_sg(p, 209u)) + i.uv;
    const float mix1 = abs(0.5f - frac(phase1)) * 2.0f;
    const float2 dir2 = float2(0.0157073177f, 0.999876618f);
    const float3 a1 = valid * bp_tex_array(p, 1u, spb_sg_uv(uv1a, p, 153u, float2(0.0f, 1.0f)), slice).rgb;
    const float3 map1 = lerp(a1, bp_tex_array(p, 1u, spb_sg_uv(uv1b, p, 153u, float2(0.0f, 1.0f)), slice).rgb, mix1);
    const float3 b1 = valid * bp_tex_array(p, 2u, spb_sg_uv(uv1a, p, 165u, dir2), slice).rgb;
    const float3 map1b = lerp(b1, bp_tex_array(p, 2u, spb_sg_uv(uv1b, p, 165u, dir2), slice).rgb, mix1);
    const float k1 = spb_sg_ramp(p, 142u, d) * spb_sg(p, 136u) * spd20_rim(p, 137u, 138u, ndv);
    const float w1 = spb_sg_blend_of(p, 213u, 229u, i.blend.x) * spb_sg(p, 236u);

    const float2 flow2 = valid * 2.0f * bp_tex_array(p, 3u, i.uv, slice).rg - 1.0f;
    const float phase2 = shader_time * spb_sg(p, 328u) + spb_sg(p, 315u);
    const float2 uv2a = flow2 * (frac(phase2) * spb_sg(p, 329u)) + i.uv;
    const float2 uv2b = flow2 * (frac(phase2 + 0.5f) * spb_sg(p, 329u)) + i.uv;
    const float3 a2 = valid * bp_tex_array(p, 4u, spb_sg_uv(uv2a, p, 273u, float2(0.0f, 1.0f)), slice).rgb;
    const float3 map2 = lerp(a2, bp_tex_array(p, 4u, spb_sg_uv(uv2b, p, 273u, float2(0.0f, 1.0f)), slice).rgb,
                             abs(0.5f - frac(phase2)) * 2.0f);
    const float k2 = spb_sg_ramp(p, 262u, d) * spb_sg(p, 256u) * spd20_rim(p, 257u, 258u, ndv);
    const float w2 = spb_sg_blend_of(p, 333u, 349u, i.blend.y) * spb_sg(p, 356u);

    const float3 rgb = map1 * spb_sg3(p, 133u) * map1b * k1 * w1 * (1.0f - w2) + map2 * spb_sg3(p, 253u) * k2 * w2;
    return float4(bpl_perframe_fog(bp_emissive(rgb * spb_sg(p, 376u)), d, i.world.y), 1.0f);
}

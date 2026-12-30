// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// The small SG-material forward programs (entry PSForward, model sgfwd): emissive layers over the structured
// matparamcb (SGMaterialParams; its layout differs per PS, so every reader takes the dwords) and gTex2DArrayTable
// slice 0. LODFADE is 1 in the preview (every mesh at full LOD) and drops out of the products. SV_Target1
// (velocity), which some of them compute, is not modelled.
#ifndef SPB_SGFWD
#define SPB_SGFWD

float spb_sg(MaterialPass p, uint dword) { return bp_matparam(p, dword * 4u); }
float3 spb_sg3(MaterialPass p, uint dword) { return float3(spb_sg(p, dword), spb_sg(p, dword + 1u), spb_sg(p, dword + 2u)); }

// SUVTransform at `dword` (uscale, vscale, uoffset, voffset, scrolldir, scrollspeed): scale, offset, then the
// scroll along `dir`, the stock's baked (cos, sin) of its scroll direction.
float2 spb_sg_uv(float2 uv, MaterialPass p, uint dword, float2 dir) {
    const float scroll = spb_sg(p, dword + 5u) * shader_time;
    return float2(spb_sg(p, dword) * uv.x + spb_sg(p, dword + 2u), spb_sg(p, dword + 1u) * uv.y + spb_sg(p, dword + 3u))
           + dir * scroll;
}

// SLayerBlend weight: sat(sat(blendweightscale x BLEND.x + blendweightoffset) / max(blendfade, 0.001)).
float spb_sg_blend(VSOut i, MaterialPass p, uint fade_dword, uint scale_dword) {
    const float w = saturate(spb_sg(p, scale_dword) * i.blend.x + spb_sg(p, scale_dword + 1u));
    return saturate(w / max(spb_sg(p, fade_dword), 0.00100000005f));
}

// tint (dword `tint`, intensity at tint + 3) x intensity x emissivescale x the map's rgb.
float3 spb_sg_emissive(MaterialPass p, uint tint, uint scale, float3 map) {
    const float k = spb_sg(p, tint + 3u);
    return spb_sg3(p, tint) * k * spb_sg(p, scale) * map;
}

// d7e18a37093e (:365-502), b52f8d7391d2, 5ea007bc619d: layer 0's emissive map at uv; alpha 1, or opacityscale x
// the map's alpha (`opacity`), and the vertex colour on the rgb (`vtxcol`).
float4 spb_sgfwd_emissive(VSOut i, MaterialPass p, bool vtxcol, bool opacity) {
    const float4 e = bp_tex(p, 0u, i.uv);
    float3 rgb = spb_sg_emissive(p, 13u, 104u, e.rgb);
    if (vtxcol) {
        rgb *= i.vtxcol;
    }
    return float4(bp_emissive(rgb), opacity ? spb_sg(p, 102u) * e.a : 1.0f);
}

// acdad8d5d334 (:587-740): the same map under layer0.uvtransform (dword 53), scrolled along v.
float4 spb_sgfwd_emissive_uv(VSOut i, MaterialPass p) {
    const float3 e = bp_tex(p, 0u, spb_sg_uv(i.uv, p, 53u, float2(0.0f, 1.0f))).rgb;
    return float4(bp_emissive(spb_sg_emissive(p, 13u, 104u, e)), 1.0f);
}

// 03eba56b7460 (:629-720): one emissive layer (layer1 in this PS's matparamcb) under its uvtransform (dword 29,
// scrolled at 102 degrees), weighted by its layer blend: rgb x emissiveblendfactor, alpha = opacityscale x
// lerp(1, map.a, opacityblendfactor).
float4 spb_sgfwd_blended(VSOut i, MaterialPass p) {
    const float4 e = bp_tex(p, 0u, spb_sg_uv(i.uv, p, 29u, float2(-0.207911700f, 0.978147626f)));
    const float w = spb_sg_blend(i, p, 125u, 141u);
    const float o = w * spb_sg(p, 149u);
    const float3 rgb = spb_sg_emissive(p, 13u, 168u, e.rgb) * i.vtxcol * (w * spb_sg(p, 148u));
    return float4(bp_emissive(rgb), spb_sg(p, 166u) * ((1.0f - o) + o * e.a));
}

// e5c751d78fc2 (:656-765): layer 0's emissive (dword 13) under its uvtransform (dword 29, scrolled along u) plus layer 1's
// (dword 101) at UV1 weighted by its layer blend x emissiveblendfactor; the sum x COLOR.rgb x emissivescale;
// alpha = opacityscale.
float4 spb_sgfwd_two_layer(VSOut i, MaterialPass p) {
    const float3 e0 = bp_tex(p, 0u, spb_sg_uv(i.uv, p, 29u, float2(1.0f, -4.37113883e-08f))).rgb;
    const float3 e1 = bp_tex(p, 1u, i.uv1).rgb;
    const float w = spb_sg_blend(i, p, 149u, 165u) * spb_sg(p, 172u);
    const float3 c0 = spb_sg3(p, 13u) * spb_sg(p, 16u) * e0;
    const float3 c1 = spb_sg3(p, 101u) * spb_sg(p, 104u) * e1 * w;
    return float4(bp_emissive(i.vtxcol * spb_sg(p, 192u) * (c1 + c0)), spb_sg(p, 190u));
}

// 738fa10c1716 (:784-974): layer 0's emissive at uv, darkened by layer 1's blend: its mask map (k 1, .r) under the mask
// uvtransform (dword 193, scrolled along v), sat(mask x customheightscale + customheightoffset), inverted when
// invertcustomheight is set, times the BLEND weight; rgb x (1 - that x emissiveblendfactor); alpha 1.
float4 spb_sgfwd_masked(VSOut i, MaterialPass p) {
    const float3 e = bp_tex(p, 0u, i.uv).rgb;
    const float mask = bp_tex(p, 1u, spb_sg_uv(i.uv, p, 193u, float2(0.0f, 1.0f))).r;
    const float b = saturate(spb_sg(p, 205u) * i.blend.x + spb_sg(p, 206u));
    float h = saturate(mask * spb_sg(p, 200u) + spb_sg(p, 201u));
    if (asuint(spb_sg(p, 202u)) != 0u) {
        h = 1.0f - h;
    }
    const float w = saturate(b / max(spb_sg(p, 189u), 0.00100000005f) * h);
    return float4(bp_emissive(spb_sg_emissive(p, 13u, 232u, e) * (1.0f - w * spb_sg(p, 212u))), 1.0f);
}
// SFadeRanges ramp at `start` (start, end): sat((d - start) / (max(end, start + 0.01) - start)).
float spb_sg_ramp(MaterialPass p, uint start, float d) {
    const float s = spb_sg(p, start);
    return saturate((d - s) / (max(spb_sg(p, start + 1u), s + 0.00999999977f) - s));
}
// spb_sg_blend's weight for any BLEND channel.
float spb_sg_blend_of(MaterialPass p, uint fade_dword, uint scale_dword, float blend) {
    const float w = saturate(spb_sg(p, scale_dword) * blend + spb_sg(p, scale_dword + 1u));
    return saturate(w / max(spb_sg(p, fade_dword), 0.00100000005f));
}
// a9d6a6c0a9e3 (:1253-1458) and 87e621feb6b1: four emissive layers summed, x emissivescale (dword 480), then the
// perframe fog; alpha 1. k 0 = layer 0's map at layer0.uvtransform (53) displaced by its flow map (k 1, at
// flowmap.uvtransform 65, offset 71) as in d5a4dc1931cb; k 2 = layer 1's at UV; k 3 = layer 2's at
// layer2.emissive.uvtransform (261) of UV displaced by its flow map (k 4, at 297, offset 303); k 5 = layer 3's at UV.
// Layer L >= 1 weighs spb_sg_blend_of(BLEND[L-1]) x emissiveblendfactor. `fades` = layer 0's near and far fades and
// layer 1's far fade, which 87e621feb6b1 does not have.
float4 spb_sgfwd_flow4(VSOut i, MaterialPass p, bool fades) {
    const float slice = float(i.arraytexidx);
    const float valid = uint(slice) != 0xFFFFFFFFu ? 1.0f : 0.0f;
    const float3 to_eye = camera_pos - i.world;
    const float d = sqrt(dot(to_eye, to_eye));

    const float2 uv0 = spb_sg_uv(i.uv, p, 53u, float2(0.0f, 1.0f));
    const float2 flow0 = bp_tex_array(p, 1u, spb_sg_uv(uv0, p, 65u, float2(0.0f, 1.0f)), slice).rg;
    const float3 e0 = bp_tex_array(p, 0u, (valid * 2.0f * flow0 - 1.0f) * spb_sg(p, 71u) + uv0, slice).rgb;
    float f0 = spb_sg(p, 16u);
    float f1 = spb_sg_ramp(p, 138u, d) * spb_sg(p, 132u);
    if (fades) {
        f0 = spb_sg_ramp(p, 22u, d) * f0 * (1.0f - spb_sg_ramp(p, 24u, d));
        f1 *= 1.0f - spb_sg_ramp(p, 140u, d);
    }
    float3 rgb = spb_sg3(p, 13u) * valid * e0 * f0;

    const float3 e1 = bp_tex_array(p, 2u, i.uv, slice).rgb;
    rgb += spb_sg3(p, 129u) * valid * e1 * f1 * (spb_sg_blend_of(p, 205u, 221u, i.blend.x) * spb_sg(p, 228u));

    const float2 flow2 = bp_tex_array(p, 4u, spb_sg_uv(i.uv, p, 297u, float2(0.0f, 1.0f)), slice).rg;
    const float2 uv2 = spb_sg_uv((valid * 2.0f * flow2 - 1.0f) * spb_sg(p, 303u) + i.uv, p, 261u, float2(0.0f, 1.0f));
    const float3 e2 = bp_tex_array(p, 3u, uv2, slice).rgb;
    const float f2 = spb_sg_ramp(p, 254u, d) * spb_sg(p, 248u) * (1.0f - spb_sg_ramp(p, 256u, d));
    rgb += spb_sg3(p, 245u) * valid * e2 * f2 * (spb_sg_blend_of(p, 321u, 337u, i.blend.y) * spb_sg(p, 344u));

    const float3 e3 = bp_tex_array(p, 5u, i.uv, slice).rgb;
    const float f3 = spb_sg_ramp(p, 370u, d) * spb_sg(p, 364u);
    rgb += spb_sg3(p, 361u) * valid * e3 * f3 * (spb_sg_blend_of(p, 437u, 453u, i.blend.z) * spb_sg(p, 460u));

    return float4(bpl_perframe_fog(bp_emissive(rgb * spb_sg(p, 480u)), d, i.world.y), 1.0f);
}

#endif

// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=d5a4dc1931cb fn=sp_d5a4dc1931cb
// @slots 19,21
// @param 13 0 layer0.emissive.tint
// @param 14 1 layer0.emissive.tint
// @param 15 2 layer0.emissive.tint
// @param 16 0 layer0.emissive.intensity
// @param 24 0 layer0.emissive.fade.farstart
// @param 25 0 layer0.emissive.fade.farend
// @param 53 0 layer0.uvtransform.uscale
// @param 54 0 layer0.uvtransform.vscale
// @param 55 0 layer0.uvtransform.uoffset
// @param 56 0 layer0.uvtransform.voffset
// @param 58 0 layer0.uvtransform.scrollspeed
// @param 65 0 layer0.flowmap.uvtransform.uscale
// @param 66 0 layer0.flowmap.uvtransform.vscale
// @param 67 0 layer0.flowmap.uvtransform.uoffset
// @param 68 0 layer0.flowmap.uvtransform.voffset
// @param 70 0 layer0.flowmap.uvtransform.scrollspeed
// @param 71 0 layer0.flowmap.offset
// @param 132 0 emissivescale
// @oracle set=15452003B5EDFAB6 element=24 model=sgfwd live=1
// The array emissive (k 0) at layer0.uvtransform, displaced by the flow map (k 1, its rg x valid x 2 - 1, times
// flowmap.offset) sampled at flowmap.uvtransform of that uv, with the far fade, then the perframe fog at the eye
// distance; alpha 1 (ps_15452003B5EDFAB6_e024_d5a4dc1931cb.ll).
#include "body_sgfwd.hlsli"
float4 sp_d5a4dc1931cb(VSOut i, MaterialPass p) {
    const float slice = float(i.arraytexidx);
    const float valid = uint(slice) != 0xFFFFFFFFu ? 1.0f : 0.0f;
    const float2 uv = spb_sg_uv(i.uv, p, 53u, float2(0.0f, 1.0f));
    const float2 flow = bp_tex_array(p, 1u, spb_sg_uv(uv, p, 65u, float2(0.0f, 1.0f)), slice).rg;
    const float3 e = bp_tex_array(p, 0u, (valid * 2.0f * flow - 1.0f) * spb_sg(p, 71u) + uv, slice).rgb;
    const float3 to_eye = camera_pos - i.world;
    const float d = sqrt(dot(to_eye, to_eye));
    const float far_start = spb_sg(p, 24u);
    const float far = saturate((d - far_start) / (max(spb_sg(p, 25u), far_start + 0.00999999977f) - far_start));
    const float3 rgb = spb_sg3(p, 13u) * valid * spb_sg(p, 132u) * e * ((1.0f - far) * spb_sg(p, 16u));
    return float4(bpl_perframe_fog(bp_emissive(rgb), d, i.world.y), 1.0f);
}

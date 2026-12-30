// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=fb2f4dd81453 fn=sp_fb2f4dd81453
// @slots 13
// @param 13 0 layer0.emissive.tint
// @param 14 1 layer0.emissive.tint
// @param 15 2 layer0.emissive.tint
// @param 16 0 layer0.emissive.intensity
// @param 24 0 layer0.emissive.fade.farstart
// @param 25 0 layer0.emissive.fade.farend
// @param 29 0 layer0.emissive.uvtransform.uscale
// @param 30 0 layer0.emissive.uvtransform.vscale
// @param 31 0 layer0.emissive.uvtransform.uoffset
// @param 32 0 layer0.emissive.uvtransform.voffset
// @param 34 0 layer0.emissive.uvtransform.scrollspeed
// @param 104 0 emissivescale
// @oracle set=15452003B5EDFAB6 element=18 model=sgfwd live=1
// 3d974505c90d's array emissive with the far fade only, x the vertex colour (applyvtxcolor is not read) under
// layer0.emissive.uvtransform; alpha 1 (ps_15452003B5EDFAB6_e018_fb2f4dd81453.ll).
#include "body_sgfwd.hlsli"
float4 sp_fb2f4dd81453(VSOut i, MaterialPass p) {
    const float slice = float(i.arraytexidx);
    const float valid = uint(slice) != 0xFFFFFFFFu ? 1.0f : 0.0f;
    const float3 e = bp_tex_array(p, 0u, spb_sg_uv(i.uv, p, 29u, float2(0.0f, 1.0f)), slice).rgb;
    const float3 to_eye = camera_pos - i.world;
    const float d = sqrt(dot(to_eye, to_eye));
    const float far_start = spb_sg(p, 24u);
    const float far = saturate((d - far_start) / (max(spb_sg(p, 25u), far_start + 0.00999999977f) - far_start));
    const float3 rgb = i.vtxcol * valid * spb_sg3(p, 13u) * spb_sg(p, 104u) * e * ((1.0f - far) * spb_sg(p, 16u));
    return float4(bp_emissive(rgb), 1.0f);
}

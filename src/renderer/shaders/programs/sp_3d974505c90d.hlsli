// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=3d974505c90d fn=sp_3d974505c90d
// @slots 18
// @param 13 0 layer0.emissive.tint
// @param 14 1 layer0.emissive.tint
// @param 15 2 layer0.emissive.tint
// @param 16 0 layer0.emissive.intensity
// @param 22 0 layer0.emissive.fade.nearstart
// @param 23 0 layer0.emissive.fade.nearend
// @param 24 0 layer0.emissive.fade.farstart
// @param 25 0 layer0.emissive.fade.farend
// @param 53 0 layer0.uvtransform.uscale
// @param 54 0 layer0.uvtransform.vscale
// @param 55 0 layer0.uvtransform.uoffset
// @param 56 0 layer0.uvtransform.voffset
// @param 58 0 layer0.uvtransform.scrollspeed
// @param 102 0 opacityscale
// @param 104 0 emissivescale
// @oracle set=15452003B5EDFAB6 element=27 model=sgfwd live=1
// Layer 0's emissive as a Texture2DArray at slice ARRAYTEXIDX under layer0.uvtransform (scrolled along v), faded in
// from nearstart to nearend and out from farstart to farend by the eye distance (each end at least 0.01 past its
// start; the enable flags are not read), x valid = (uint(slice) != ~0); alpha valid x opacityscale x the map's alpha
// x LODFADE, 1 in the preview (ps_15452003B5EDFAB6_e027_3d974505c90d.ll).
#include "body_sgfwd.hlsli"
float4 sp_3d974505c90d(VSOut i, MaterialPass p) {
    const float slice = float(i.arraytexidx);
    const float valid = uint(slice) != 0xFFFFFFFFu ? 1.0f : 0.0f;
    const float4 e = bp_tex_array(p, 0u, spb_sg_uv(i.uv, p, 53u, float2(0.0f, 1.0f)), slice);
    const float3 to_eye = camera_pos - i.world;
    const float d = sqrt(dot(to_eye, to_eye));
    const float near_start = spb_sg(p, 22u);
    const float far_start = spb_sg(p, 24u);
    const float near = saturate((d - near_start) / (max(spb_sg(p, 23u), near_start + 0.00999999977f) - near_start));
    const float far = saturate((d - far_start) / (max(spb_sg(p, 25u), far_start + 0.00999999977f) - far_start));
    const float fade = near * spb_sg(p, 16u) * (1.0f - far);
    const float3 rgb = spb_sg3(p, 13u) * valid * spb_sg(p, 104u) * e.rgb * fade;
    return float4(bp_emissive(rgb), valid * spb_sg(p, 102u) * e.a);
}

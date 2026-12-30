// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=08e388d99939 fn=sp_08e388d99939
// @slots 18,21
// @param 13 0 layer0.emissive.tint
// @param 14 1 layer0.emissive.tint
// @param 15 2 layer0.emissive.tint
// @param 16 0 layer0.emissive.intensity
// @param 101 0 layer1.emissive.tint
// @param 102 1 layer1.emissive.tint
// @param 103 2 layer1.emissive.tint
// @param 104 0 layer1.emissive.intensity
// @param 149 0 layer1.blend.blendfade
// @param 165 0 layer1.blend.blendweightscale
// @param 166 0 layer1.blend.blendweightoffset
// @param 172 0 layer1.blend.emissiveblendfactor
// @param 192 0 emissivescale
// @oracle set=15452003B5EDFAB6 element=7 model=sgfwd live=1
// Two emissive layers (ps_15452003B5EDFAB6_e007_08e388d99939.ll :1-320): each layer's tint x intensity x its array map
// (slice ARRAYTEXIDX, x valid), layer 1 weighted by its layer blend (BLEND.x) x emissiveblendfactor and layer 0 by the
// rest, times the vertex colour and emissivescale; then the perframe fog, alpha 1. The decal clusters are not
// modelled. k 0 = layer 0's emissive map, 1 = layer 1's.
#include "body_sgfwd.hlsli"

float4 sp_08e388d99939(VSOut i, MaterialPass p) {
    const float slice = float(i.arraytexidx);
    const float valid = uint(slice) != 0xFFFFFFFFu ? 1.0f : 0.0f;
    const float w = spb_sg_blend(i, p, 149u, 165u) * spb_sg(p, 172u);
    const float3 e0 = spb_sg3(p, 13u) * valid * spb_sg(p, 16u) * bp_tex_array(p, 0u, i.uv, slice).rgb;
    const float3 e1 = spb_sg3(p, 101u) * valid * spb_sg(p, 104u) * bp_tex_array(p, 1u, i.uv, slice).rgb;
    const float3 rgb = i.vtxcol * spb_sg(p, 192u) * (e0 * (1.0f - w) + e1 * w);
    const float3 to_eye = camera_pos - i.world;
    return float4(bpl_perframe_fog(bp_emissive(rgb), sqrt(dot(to_eye, to_eye)), i.world.y), 1.0f);
}

// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=42163f3b4779 fn=sp_42163f3b4779
// @oracle set=939B045FD597B6CF element=0 model=volume live=1
//
// ps_939B045FD597B6CF_e000_42163f3b4779.ll (G-LIT-DECAL-VOL-REFL-2T, body 788ff68a25; lobby_b_combat's dynamic
// meshes): ed2bce7138c6's PS with the vertex colour as its emissive. It samples no material texture; albedo and F0
// are 0 until a decal writes them, so without the preview's decal clusters the output is the fogged emissive
// COLOR.rgb x (0.446, 5 pow(0, 2.2) = 0, 1.079) (:659-664). Bound, not held: the vertex colour gives it its look
// (i.vtxcol, the dynamic VS's pow(COLOR0, 2.2) x the instance colour). No reflection probe, no runtime light.
// SV_Target1 (velocity) is not modelled.

#include "body_decal_volume.hlsli"

float4 sp_42163f3b4779(VSOut i, MaterialPass p) {
    return spb_decal_volume(i, i.vtxcol * float3(0.445966423f, 0.0f, 1.07882094f));
}

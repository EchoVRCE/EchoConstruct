// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=06e764497448 fn=sp_06e764497448
// @slots 21,22,23,24
// @oracle set=950E0686E3A5C9A3 element=0 model=vlit live=1
#include "body_volume_decal.hlsli"
// dd4d81644c27's body on ps_950E0686E3A5C9A3_e000_06e764497448.ll without the emissive map: the decals start
// from the constant emissive (0.1, 0.0883, 0.0851) (:332-334). k 0 normals, 1 albedo, 2 specular, 3 components.
float4 sp_06e764497448(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    SpvSurface s = spb_vlit_decal_composite(i, p, f, 0u, 1u, 2u, 3u);
    s.emissive = float3(0.100000001f, 0.0883179605f, 0.0851252154f);
    return spb_vlit_decal_lit(i, f, s, spb_vlit_decal_metal_keep(p, 3u, i));
}

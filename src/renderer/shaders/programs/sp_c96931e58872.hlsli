// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=c96931e58872 fn=sp_c96931e58872
// @slots 21,22,23,24
// @oracle set=08A5D024055D7A45 element=0 model=vlit live=1
#include "body_volume_decal.hlsli"
// 06e764497448's body (ps_08A5D024055D7A45_e000_c96931e58872.ll) with the decals starting from emissive 0 (:726-728)
// and the composite maps in another order: k 0 albedo, 1 normals, 2 components, 3 specular.
float4 sp_c96931e58872(VSOut i, MaterialPass p) {
    const BplFrame f = bpl_frame(i);
    SpvSurface s = spb_vlit_decal_composite(i, p, f, 1u, 0u, 3u, 2u);
    s.emissive = float3(0.0f, 0.0f, 0.0f);
    return spb_vlit_decal_lit(i, f, s, spb_vlit_decal_metal_keep(p, 2u, i));
}

// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=47204c265e73 fn=sp_47204c265e73
// @slots 23,25,30,22,21,24
// @param 0 0 k_emissive_scale
// @param 1 0 layer1_blend_mask_offset
// @oracle set=D9302CBBF5946107 element=0 model=vlit live=1
// G-LIT-DECAL-LM-VOL-REFL-MP-2T, body 954f3fb17a, a combat dynamic mesh: two rim-lit emissive layers blended by BLEND.x.
// The clustered decals over it, lit by its irradiance volume with lightmap AO (body_volume_decal.hlsli). Not modelled: SV_Target1.
#include "body_volume_decal.hlsli"
float4 sp_47204c265e73(VSOut i, MaterialPass p) {
    return spb_vlit_decal_rim2(i, p, float3(0.817497671f, 3.54999995f, 0.545971036f), float3(1.60114408f, 6.95300007f, 1.06933427f),
                               float3(2.30281043f, 10.0f, 0.598271847f), float3(7.7111907f, 33.4860001f, 5.14996815f));
}

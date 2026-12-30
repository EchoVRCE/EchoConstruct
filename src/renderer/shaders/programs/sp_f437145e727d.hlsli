// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=f437145e727d fn=sp_f437145e727d
// @slots 22,25,30,21,24,20
// @param 0 0 k_emissive_scale
// @param 1 0 layer1_blend_mask_offset
// @oracle set=8C39F25FC1787C0F element=0 model=vlit live=1
// G-LIT-DECAL-LM-VOL-REFL-MP-2T, body 954f3fb17a, a combat dynamic mesh: two rim-lit emissive layers blended by BLEND.x (47204c265e73's code, other tints, other slots).
// The clustered decals over it, lit by its irradiance volume with lightmap AO (body_volume_decal.hlsli). Not modelled: SV_Target1.
#include "body_volume_decal.hlsli"
float4 sp_f437145e727d(VSOut i, MaterialPass p) {
    return spb_vlit_decal_rim2(i, p, float3(0.0042662099f, 0.934270024f, 1.92338562f), float3(0.45718652f, 3.72431445f, 6.95300007f),
                               float3(0.0226294547f, 1.90462637f, 10.0f), float3(0.0122939479f, 8.2643652f, 33.4860001f));
}

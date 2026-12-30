// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=dd4d81644c27 fn=sp_dd4d81644c27
// @slots 20,25,21,22,23
// @param 0 0 layer0_emissive_intensity
// @oracle set=81BCE9BD0FA77DA1 element=0 model=vlit live=1
// G-LIT-DECAL-LM-VOL-REFL-MP-2T, body fa8a1b1037, a combat dynamic mesh: the composite surface with one tinted emissive map.
// The clustered decals over it, lit by its irradiance volume with lightmap AO (body_volume_decal.hlsli). Not modelled: SV_Target1.
#include "body_volume_decal.hlsli"
float4 sp_dd4d81644c27(VSOut i, MaterialPass p) {
    return spb_vlit_decal_emissive(i, p, float3(0.197516084f, 0.154152289f, 0.180144697f));
}

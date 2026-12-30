// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=9ac3a747655e fn=sp_9ac3a747655e
// @slots 20,21
// @param 0 0 layer0_emissive_intensity
// @param 1 0 layer1_emissive_intensity
// @oracle set=ECCB89E355B8E2A1 element=0 model=vlit live=1
// G-LIT-DECAL-LM-VOL-REFL-MP-2T, body 88ece5e96c, a combat dynamic mesh: 394efa2333df's code with another tint.
// The clustered decals over it, lit by its irradiance volume with lightmap AO (body_volume_decal.hlsli). Not modelled: SV_Target1.
#include "body_volume_decal.hlsli"
float4 sp_9ac3a747655e(VSOut i, MaterialPass p) {
    return spb_vlit_decal_paint(i, p, float3(1.0f, 0.133208513f, 0.227136597f));
}

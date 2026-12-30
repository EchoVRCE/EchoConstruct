// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=394efa2333df fn=sp_394efa2333df
// @slots 20,21
// @param 0 0 layer0_emissive_intensity
// @param 1 0 layer1_emissive_intensity
// @oracle set=CDC232713478D6E3 element=0 model=vlit live=1
// G-LIT-DECAL-LM-VOL-REFL-MP-2T, body 88ece5e96c, a combat dynamic mesh: a COLOR-tinted emissive under a BLEND.x paint mask.
// The clustered decals over it, lit by its irradiance volume with lightmap AO (body_volume_decal.hlsli). Not modelled: SV_Target1.
#include "body_volume_decal.hlsli"
float4 sp_394efa2333df(VSOut i, MaterialPass p) {
    return spb_vlit_decal_paint(i, p, float3(0.0090214815f, 0.579546332f, 1.0f));
}

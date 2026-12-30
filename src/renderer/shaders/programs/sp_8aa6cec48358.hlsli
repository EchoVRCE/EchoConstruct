// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=8aa6cec48358 fn=sp_8aa6cec48358
// @slots 23,25,30,22,20,24
// @param 0 0 k_emissive_scale
// @param 1 0 layer1_blend_mask_offset
// @oracle set=4050A89AC821B9C5 element=0 model=vlit live=1
// G-LIT-DECAL-LM-VOL-REFL-MP-2T, body a116a330b2, a combat dynamic mesh: 954f3fb17a's two rim-lit emissive layers
// (other tints, other slots). Layer 1's green tint is 10 * pow(0, 2.2), which the stock evaluates at run time as 0.
// The clustered decals over it, lit by its irradiance volume with lightmap AO (body_volume_decal.hlsli). Not modelled: SV_Target1.
#include "body_volume_decal.hlsli"
float4 sp_8aa6cec48358(VSOut i, MaterialPass p) {
    return spb_vlit_decal_rim2(i, p, float3(0.904951513f, 0.00803345628f, 0.569574177f), float3(6.31017923f, 0.669338107f, 6.95300007f),
                               float3(9.32275867f, 0.0f, 10.0f), float3(7.73521948f, 0.280379474f, 33.4860001f));
}

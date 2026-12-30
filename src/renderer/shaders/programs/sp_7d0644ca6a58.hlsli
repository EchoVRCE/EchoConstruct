// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// @program ps=7d0644ca6a58 fn=sp_7d0644ca6a58
// @slots 20,26,31,21,24,23,32,25
// @param 0 0 k_emissive_scale
// @param 1 0 layer2_lighting_blend_alpha
// @param 2 0 layer1_blend_mask_offset
// @param 3 0 layer2_emissive_intensity
// @param 4 0 layer2_rim_tint_color
// @param 5 1 layer2_rim_tint_color
// @param 6 2 layer2_rim_tint_color
// @param 8 0 layer2_emissive_tint_color
// @param 9 1 layer2_emissive_tint_color
// @param 10 2 layer2_emissive_tint_color
// @param 12 0 layer1_emissive_intensity
// @oracle set=35D273012ED31C7B element=0 model=vlit live=1
// G-LIT-DECAL-LM-VOL-REFL-MP-3T, the grenade's held / deployed / active emissive layers: 47204c265e73's two rim-lit
// layers plus a third over both, weighted by the active-blend mask and BLEND.y (body_volume_decal.hlsli).
// Not modelled: SV_Target1.
#include "body_volume_decal.hlsli"
float4 sp_7d0644ca6a58(VSOut i, MaterialPass p) {
    return spb_vlit_decal_rim3(i, p, float3(1.07254481f, 3.54999995f, 2.80206227f), float3(2.10067725f, 6.95300007f, 5.48809576f),
                               float3(0.00226294552f, 1.0f, 0.560498416f), float3(10.1169682f, 33.4860001f, 26.4309464f));
}

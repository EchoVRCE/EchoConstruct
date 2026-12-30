// NOTICE: adapted from Echo VR's shaders, solely for interoperability (an accurate material preview). This is not
// original EchoConstruct work and is excluded from EchoConstruct's MIT licence. All rights belong to their
// respective owners (Echo VR's developer and publisher); no ownership is claimed, EchoConstruct is not affiliated
// with or endorsed by them, and this file will be removed on a rights holder's request. See NOTICE and LICENSE.
// The volume-lit lightmapped static bodies of packet W04d (model dynlit3): included by their modules.
#ifndef SPB_W04D_VOLUME_STATIC
#define SPB_W04D_VOLUME_STATIC
#include "body_layer_surfaces.hlsli"

// Body e5687acffd (ps_F654BC269D0F03CB_e000_6e4308b91456.ll), G-LIT-DECAL-LM-VOL-2T on static instances: the teal
// spb_layer_glow_surface (body_layer_surfaces.hlsli) lit by the dynamic volume template (spd3_volume_radiance,
// 80c822dae49e) with two static changes: the probe and light mask come from LPIDX (:747-748), and AO0 does not
// occlude the volume diffuse (:2341-2350).
// A static instance's draw binds the engine's default irradiance set: the draw builder passes no volume
// table (a2[3] = 0), so its (flags & 0x28) == 0x28 query never runs. The preview's kDefaultIrradiance is that set:
// the four k_irradiance taps read 0 and both shadow volumes 1, leaving the probe, lights and emissive.
// k 0 = composite_diffuse, 1 = composite_specular, 2 = composite_components, 3 = composite_normals, 4 = the wave
// normal (uv / 2), 5 = the layer mask, 6 = the layer normal.
float4 spb_w04d_vol_static_layer_glow(VSOut i, MaterialPass p, float3 glow_tint);
float4 spb_w04d_vol_static_layer(VSOut i, MaterialPass p) {
    return spb_w04d_vol_static_layer_glow(i, p, float3(0.045759201f, 0.350584388f, 0.361336112f));
}
// e40467d1e8 is this body with a (1, 0.2349, 0.3838) glow. `dynamic_instance`: the body's dynamic permutation
// (spd3_volume_radiance_instance), e.g. 818be015de49.
float4 spb_w04d_vol_layer_glow(VSOut i, MaterialPass p, bool dynamic_instance, float3 glow_tint) {
    const BplFrame f = bpl_frame(i);
    float3 glow;
    const BplSurface s = spb_layer_glow_surface(i, p, f, glow_tint, glow);
    return float4(spd3_volume_radiance_instance(i, f, s, glow, dynamic_instance), 1.0f);
}
// The three-layer glow surface (spb_layer_glow3_surface), e.g. 3f3542f908e9 and its static permutation 411bb11d126c.
float4 spb_w04d_vol_layer_glow3(VSOut i, MaterialPass p, bool dynamic_instance, float3 tint1, float3 tint2, float3 tint3) {
    const BplFrame f = bpl_frame(i);
    float3 glow;
    const BplSurface s = spb_layer_glow3_surface(i, p, f, tint1, tint2, tint3, glow);
    return float4(spd3_volume_radiance_instance(i, f, s, glow, dynamic_instance), 1.0f);
}
float4 spb_w04d_vol_static_layer_glow(VSOut i, MaterialPass p, float3 glow_tint) {
    return spb_w04d_vol_layer_glow(i, p, false, glow_tint);
}

#endif

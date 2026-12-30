// The preview's irradiance-volume term (BK13b): a dynamic placement is lit from its nearest volume
// (chosen on the CPU by volume_scene.cpp; a static never queries one, see
// volume_scene.hpp) through the BK8a law. The includer declares volume_textures, volume_rows, lightmap_sampler (the
// engine's k_linear_clamp_sampler), world_ambient_irradiance and ggx_irradiance_intensity.
//
// dirshadow / lightshadow (volume_shadows) gate the runtime light terms (BK8a: the 0x80 directional
// and 0x40 clustered lights); scene.hlsl applies them.

#include "volume_law.hlsli"

#define VOLUME_ROWS 5u   // k_irradiance_transform's four rows, then the shadow box

float3 volume_term(uint volume, float3 world, float3 n, float3 albedo) {
    const uint row = volume * VOLUME_ROWS;
    const float4x4 to_unit = float4x4(volume_rows[row], volume_rows[row + 1u], volume_rows[row + 2u], volume_rows[row + 3u]);
    const float3 uvw = volume_uvw(to_unit, world);
    const uint t = volume * 4u;
    const float3 e = volume_irradiance(volume_textures[NonUniformResourceIndex(t)],
                                       volume_textures[NonUniformResourceIndex(t + 1u)],
                                       volume_textures[NonUniformResourceIndex(t + 2u)],
                                       volume_textures[NonUniformResourceIndex(t + 3u)], lightmap_sampler, uvw, n);
    return volume_ambient(e, albedo, world_ambient_irradiance, ggx_irradiance_intensity);
}

// dirshadow and lightshadow, .r of the baked shadow volumes at the irradiance uvw (7014357709ad5097
// :772-774), read from the atlas (volume_scene.cpp). The box row holds the volume's interior z origin
// and size; its interior starts at x = y = 1. Saturating uvw is what the clamp sampler does past the edge.
float2 volume_shadows(uint volume, float3 world) {
    const uint row = volume * VOLUME_ROWS;
    const float4x4 to_unit = float4x4(volume_rows[row], volume_rows[row + 1u], volume_rows[row + 2u], volume_rows[row + 3u]);
    const float3 uvw = saturate(volume_uvw(to_unit, world));
    const float4 box = volume_rows[row + 4u];
    uint w, h, d;
    volume_shadow_atlas.GetDimensions(w, h, d);
    const float3 texel = uvw * box.yzw + float3(1.0f, 1.0f, box.x);
    return volume_shadow_atlas.SampleLevel(lightmap_sampler, texel / float3(w, h, d), 0);
}

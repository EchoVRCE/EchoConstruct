// The irradiance-volume sampling law of the game's forward shaders (BK8a), the HLSL twin of the
// volume section of baked_gi.hpp. Line numbers cite b9f73017f12fb4d4 (element 0 PS of shipped
// shaderset 0xF73929F7226D3985), disassembled with dxc -dumpbin.md has the rest.

// k_irradiance_transform, row-major, applied to a row vector: the OBB maps to [-1, 1]^3. :573-588
float3 volume_uvw(float4x4 to_unit, float3 p) {
    const float3 u = p.x * to_unit[0].xyz + p.y * to_unit[1].xyz + p.z * to_unit[2].xyz + to_unit[3].xyz;
    return u * 0.5f + 0.5f;
}

// One channel: t0 is the DC, (t3, t1, t2) the X, Y, Z terms biased at 0.5. The same lobe as the
// 4-slice lightmap (gi_term.hlsli); a zero-length direction takes the limit, as baked_gi.cpp does. :601-735
float volume_lobe(float t0, float t1, float t2, float t3, float3 n) {
    if (!(t0 > 0.0f)) return 0.0f;
    const float3 v = t0 * (float3(t3, t1, t2) * 2.0f - 1.0f);
    const float len = length(v);
    const float r = len / t0;
    const float p = 2.0f * r + 1.0f;
    const float q = (1.0f - r) / (1.0f + r);
    const float s = (1.0f - q) * (2.0f * r + 2.0f);
    float ndl = 0.5f;
    if (len > 0.0f) ndl = (dot(float3(v.x / len, v.y / len, v.z / len), n) + 1.0f) * 0.5f;
    return (s * pow(abs(ndl), p) + q) * t0;
}

// k_irradiance_0..3 sampled once each at LOD 0 through k_linear_clamp_sampler. :589-599
float3 volume_irradiance(Texture3D<float4> irr0, Texture3D<float4> irr1, Texture3D<float4> irr2,
                         Texture3D<float4> irr3, SamplerState linear_clamp, float3 uvw, float3 n) {
    const float3 t0 = irr0.SampleLevel(linear_clamp, uvw, 0).rgb;
    const float3 t1 = irr1.SampleLevel(linear_clamp, uvw, 0).rgb;
    const float3 t2 = irr2.SampleLevel(linear_clamp, uvw, 0).rgb;
    const float3 t3 = irr3.SampleLevel(linear_clamp, uvw, 0).rgb;
    return float3(volume_lobe(t0.r, t1.r, t2.r, t3.r, n),
                  volume_lobe(t0.g, t1.g, t2.g, t3.g, n),
                  volume_lobe(t0.b, t1.b, t2.b, t3.b, n));
}

// The shade-time product: E / PI * k_ggx_irradiance_intensity * albedo * k_world_ambient_irradiance. :736-750
float3 volume_ambient(float3 e, float3 albedo, float3 world_ambient_irradiance, float ggx_irradiance_intensity) {
    return ggx_irradiance_intensity * albedo * (e * 0.31830987f) * world_ambient_irradiance;
}

// The baked shadow volumes: .r at the same uvw (7014357709ad5097 :772-774). dirshadow gates the
// directional light whose SGForwardLight flags carry 0x80; lightshadow gates a clustered light
// whose flags carry 0x40 (:1081-1083, :1341, :2162-2170). BK14 owns those light terms.
float volume_shadow(Texture3D<float> shadow, SamplerState linear_clamp, float3 uvw) {
    return shadow.SampleLevel(linear_clamp, uvw, 0);
}

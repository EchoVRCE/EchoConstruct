// NOTICE: parts of this file are adapted from, or describe, Echo VR's shaders, solely for interoperability (an
// accurate material preview). They are not original EchoConstruct work and this file is excluded from
// EchoConstruct's MIT licence. All rights belong to their respective owners (Echo VR's developer and publisher); no
// ownership is claimed, EchoConstruct is not affiliated with or endorsed by them, and the adapted parts will be
// removed on a rights holder's request. See NOTICE and LICENSE.
// The ambient specular term: the instance's reflection probe, box-projected, prefiltered by
// roughness, weighted by the environment-BRDF fit, the lightmap's bent occlusion and the level's
// k_world_ambient_spec (BAKE design 3.2, packet BK13c). Transcribed from the game's lit forward PS,
// shaderset 0x15452003B5EDFAB6 element 11 (`ps_09.ll`), with element 10 (`ps_03.ll:2455-2680`)
// agreeing operation for operation. Line numbers below are ps_09.ll.
//
// Inputs are the shader's own: `world` = WORLDPOS, `n` the shading normal, `v` = normalize(camera -
// world), `roughness` the perceptual roughness (max(sqrtroughness * specular.g, 0.001) before the
// layer blend), `spec_colour` the specular reflectance (lerp(0.03, base, metallic) through the layer
// blend, %1377-%1379), `occlusion` the bent-cone term below or 1 without a lightmap, `sgopts` =
// k_sgopts.xy (perframecb @848 = ambient +48 sg_rough_cutoff, +52 cubemap_offset).

struct ProbeBoxRecord {   // gProbeBoxTable row, 32 B; probe_scene.hpp packs it
    uint4 a;              // snorm16 quat xy, quat zw, pos.x, pos.y
    uint4 b;              // pos.z, min.xy, min.z | max.x, max.yz
};

float snorm16_low(uint word)  { return max(float(int(word << 16) >> 16) * 3.0518509e-05f, -1.0f); }
float snorm16_high(uint word) { return max(float(int(word) >> 16) * 3.0518509e-05f, -1.0f); }

// v' = v + w * t + cross(a, t), t = 2 * cross(a, v): a = -q.xyz takes world to box-local, a = q.xyz back.
float3 quat_rotate(float3 a, float w, float3 v) {
    const float3 t = 2.0f * cross(a, v);
    return v + w * t + cross(a, t);
}

// :2994-3162. The reflection ray from `world` is intersected with the probe's box in its local frame
// and the cube is looked up along probe -> hit point.
float3 probe_box_direction(ProbeBoxRecord box, float3 world, float3 r) {
    const float4 q = float4(snorm16_low(box.a.x), snorm16_high(box.a.x), snorm16_low(box.a.y), snorm16_high(box.a.y));
    const float3 pos = float3(asfloat(box.a.z), asfloat(box.a.w), asfloat(box.b.x));
    const float3 lo = float3(f16tof32(box.b.y), f16tof32(box.b.y >> 16), f16tof32(box.b.z));
    const float3 hi = float3(f16tof32(box.b.z >> 16), f16tof32(box.b.w), f16tof32(box.b.w >> 16));

    const float3 local_r = quat_rotate(-q.xyz, q.w, r);
    const float3 local_p = quat_rotate(-q.xyz, q.w, world - pos);
    const float3 plane = float3(local_r.x > 0.0f ? hi.x : lo.x, local_r.y > 0.0f ? hi.y : lo.y,
                                local_r.z > 0.0f ? hi.z : lo.z);
    const float3 t = (plane - local_p) / local_r;
    const float3 hit = min(min(t.x, t.y), t.z) * local_r + local_p;
    return quat_rotate(q.xyz, q.w, hit * rsqrt(dot(hit, hit)));
}

// :2497-2537. a = AO0, b = AO1 at LIGHTUV; the reflection ray in the vertex (T, B, N) basis.
float ambient_spec_occlusion(float4 ao0, float4 ao1, float3 r, float3 tangent, float3 bitangent, float3 normal) {
    const float3 p = float3(dot(r, tangent), dot(r, bitangent), dot(r, normal));
    const float  k = rsqrt(dot(p, p));
    const float  towards_n = (ao1.x * 1.9999999f - 0.99999994f) * (2.0f * p.z * k - 1.0f);
    const float  across = ((0.99999994f - ao1.y * 1.9999999f) * p.x + (0.99999994f - ao0.y * 1.9999999f) * p.y) * k;
    return saturate(ao0.x + towards_n + across);
}

// :3165-3188, the analytic environment-BRDF fit: spec_colour * scale + bias.
float3 ambient_spec_env_brdf(float3 spec_colour, float roughness, float n_dot_v) {
    const float nv2 = n_dot_v * n_dot_v;
    const float a = roughness * roughness;
    const float bias = saturate(roughness * 0.030661345f - 0.045474775f + 0.023829972f / (a * roughness + 0.027245818f + nv2));
    const float scale = saturate(0.99108642f - a * 0.36384827f + roughness * 0.4123677f * nv2
                                 - a * 0.75863439f * n_dot_v - bias);
    return spec_colour * scale + bias;
}

// Weight of the probe against the SG path, :2472-2476: zero at and past sg_rough_cutoff.
float ambient_spec_probe_weight(float roughness, float2 sgopts) {
    return 1.0f - saturate((roughness - sgopts.x + sgopts.y) / sgopts.y);
}

// :2487-2497 and :3162-3209. Returns the radiance the game adds to the specular sum.
float3 ambient_specular(TextureCubeArray<float4> cubes, SamplerState linear_clamp, ProbeBoxRecord box, uint probe,
                        float3 world, float3 n, float3 v, float roughness, float3 spec_colour, float occlusion,
                        float2 sgopts, float3 world_ambient_spec) {
    const float weight = ambient_spec_probe_weight(roughness, sgopts);
    if (!(weight > 0.0f)) return float3(0.0f, 0.0f, 0.0f);
    const float3 r = -v - 2.0f * dot(-v, n) * n;
    const float3 dir = probe_box_direction(box, world, r);
    const float3 radiance = cubes.SampleLevel(linear_clamp, float4(dir, float(probe & 255u)), roughness * 8.0f).rgb;
    const float3 env = ambient_spec_env_brdf(spec_colour, roughness, saturate(dot(n, v)));
    return radiance * (occlusion * weight) * env * world_ambient_spec;
}

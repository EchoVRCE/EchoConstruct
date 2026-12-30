// NOTICE: parts of this file are adapted from, or describe, Echo VR's shaders, solely for interoperability (an
// accurate material preview). They are not original EchoConstruct work and this file is excluded from
// EchoConstruct's MIT licence. All rights belong to their respective owners (Echo VR's developer and publisher); no
// ownership is claimed, EchoConstruct is not affiliated with or endorsed by them, and the adapted parts will be
// removed on a rights holder's request. See NOTICE and LICENSE.
// The preview's baked GI term: lightmap irradiance per static instance (BAKE design 7), from PF3.
// The includer declares gi_lightmap and lightmap_sampler. A set's GI starts at slice k * set, k the
// page's own slice count: 4 for the directional form, 5 for the basis form, 1 for a page with no ao0.

// The 4-slice directional lightmap, one colour channel at a time, transcribed in baked_gi.cpp from
// ps_09.ll:2566-2679: slices (0, 3, 1, 2) are DC and the X, Y, Z of a per-channel direction; the
// lobe is (s * |(dot(d, N) + 1) / 2|^p + q) * DC with r normalised by DC. tests/lighting_main.cpp
// holds the CPU twin.
float3 gi_irradiance(float2 uv, int set, float3 n) {
    const float base = float(set) * 4.0f;
    const float3 dc = gi_lightmap.SampleLevel(lightmap_sampler, float3(uv, base), 0).rgb;
    const float3 t1 = gi_lightmap.SampleLevel(lightmap_sampler, float3(uv, base + 1.0f), 0).rgb;
    const float3 t2 = gi_lightmap.SampleLevel(lightmap_sampler, float3(uv, base + 2.0f), 0).rgb;
    const float3 t3 = gi_lightmap.SampleLevel(lightmap_sampler, float3(uv, base + 3.0f), 0).rgb;
    float3 e = float3(0.0f, 0.0f, 0.0f);
    [unroll] for (uint c = 0; c < 3; ++c) {
        const float d = dc[c];
        if (!(d > 0.0f)) continue;
        const float3 v = d * (float3(t3[c], t1[c], t2[c]) * 2.0f - 1.0f);
        const float len = length(v);
        const float r = len / d;
        const float p = 2.0f * r + 1.0f;
        const float q = (1.0f - r) / (1.0f + r);
        const float s = (1.0f - q) * (2.0f * r + 2.0f);
        const float ndl = len > 0.0f ? (dot(v / len, n) + 1.0f) * 0.5f : 0.5f;
        e[c] = (s * pow(abs(ndl), p) + q) * d;
    }
    return e;
}

// A one-slice page (GI without ao0): the DC alone, which is gi_irradiance with no direction (r = 0, so s = 0, q = 1).
float3 gi_irradiance_dc(float2 uv, int set) {
    return max(gi_lightmap.SampleLevel(lightmap_sampler, float3(uv, float(set)), 0).rgb, 0.0f);
}

// The lightmap's SH4 as the specular source of a surface too rough for its probe
// [ps_09.ll:2593-2634 decode, 2771-2976 ComputeSHContribution]: the radiance along +-X, +-Y, +-Z (each
// axis turned to N's side) through GGX with alpha floored at 0.25, Smith visibility with
// k = (alpha / 2 + 1/2)^2 and Schlick on dot(L, H). The caller weights it by the SG share of the
// roughness split and k_world_ambient_spec.
// A one-slice page (k = 1) has the DC band only.
float3 gi_sh_specular(float2 uv, int set, uint slices, float3 n, float3 v, float roughness, float3 f0) {
    const bool   directional = slices != 1u;
    const float  base = float(set) * (directional ? 4.0f : 1.0f);
    const float3 dc = gi_lightmap.SampleLevel(lightmap_sampler, float3(uv, base), 0).rgb;
    const float3 c_y = directional ? 2.0f * dc * (gi_lightmap.SampleLevel(lightmap_sampler, float3(uv, base + 1.0f), 0).rgb * 2.0f - 1.0f) : float3(0.0f, 0.0f, 0.0f);
    const float3 c_z = directional ? 2.0f * dc * (gi_lightmap.SampleLevel(lightmap_sampler, float3(uv, base + 2.0f), 0).rgb * 2.0f - 1.0f) : float3(0.0f, 0.0f, 0.0f);
    const float3 c_x = directional ? 2.0f * dc * (gi_lightmap.SampleLevel(lightmap_sampler, float3(uv, base + 3.0f), 0).rgb * 2.0f - 1.0f) : float3(0.0f, 0.0f, 0.0f);
    const float  pi = 3.14159274f;
    const float  a = max(roughness * roughness, 0.25f);
    const float  a2 = a * a;
    const float  k = (a * 0.5f + 0.5f) * (a * 0.5f + 0.5f);
    const float  n_dot_v = saturate(dot(n, v));
    const float  vis_v = 1.0f / (sqrt(n_dot_v * n_dot_v * (1.0f - k) + k) + n_dot_v);
    const float  f0_gate = saturate(dot(f0, float3(333.0f, 333.0f, 333.0f)));
    float3 sum = float3(0.0f, 0.0f, 0.0f);
    [unroll] for (uint axis = 0; axis < 3; ++axis) {
        float3 l = float3(axis == 0u ? 1.0f : 0.0f, axis == 1u ? 1.0f : 0.0f, axis == 2u ? 1.0f : 0.0f);
        if (dot(l, n) < 0.0f) l = -l;
        const float3 radiance = max(0.2820948f * dc + 0.4886025f * (c_x * l.x + c_y * l.y + c_z * l.z), 0.0f) * pi;
        const float  n_dot_l = saturate(dot(l, n));
        if (!(n_dot_l > 0.0f)) continue;
        const float3 h = normalize(v + l);
        const float  n_dot_h = saturate(dot(n, h));
        const float  vis_l = 1.0f / (sqrt(n_dot_l * n_dot_l * (1.0f - k) + k) + n_dot_l);
        const float  lobe = (a2 - 1.0f) * n_dot_h * n_dot_h + 1.0f;
        const float  d = a2 / (lobe * lobe * pi);
        const float3 f = f0 + (1.0f - f0) * pow(1.0f - saturate(dot(l, h)), 5.0f);
        sum += radiance * (vis_v * d * vis_l * n_dot_l * f0_gate) * f;
    }
    return sum;
}

// The 5-basis lightmap [_q2_4E7E_v00_ps.ll:2138-2312 per tap], transcribed in baked_gi.cpp
// (gi_diffuse_basis5, gi_ambient_basis5): slice 5 * set + i is the radiance arriving from a fixed
// direction d_i = t T + b B + n N of the vertex tangent frame, B = cross(N, T) * T.w. The literals
// are baked_gi.cpp's kGiBasis and kGiBasisTapWeight.
static const float3 kGiBasis5[5] = {
    float3( 0.839526355f, -0.534037054f, 0.100000001f),
    float3(-0.247647554f,  0.921233237f, 0.300000042f),
    float3(-0.399156392f, -0.768553317f, 0.500000000f),
    float3( 0.670809269f,  0.244979382f, 0.700000107f),
    float3(-0.402912945f,  0.166315958f, 0.900000095f),
};
static const float kGiBasis5TapWeight = 0.865975976f;

float3 gi_basis5_direction(uint tap, float4 tangent, float3 normal) {
    const float3 bitangent = cross(normal, tangent.xyz) * tangent.w;
    return kGiBasis5[tap].x * tangent.xyz + kGiBasis5[tap].y * bitangent + kGiBasis5[tap].z * normal;
}

// W * SUM_i T_i * saturate(dot(d_i, n)): the E that shade_forward's (1/PI) * albedo * k_world_ambient
// multiplies, the same four factors as the 4-slice form.
float3 gi_irradiance_basis5(float2 uv, int set, float3 n, float4 tangent) {
    const float base = float(set) * 5.0f;
    float3 e = float3(0.0f, 0.0f, 0.0f);
    [unroll] for (uint tap = 0; tap < 5u; ++tap) {
        const float3 t = gi_lightmap.SampleLevel(lightmap_sampler, float3(uv, base + float(tap)), 0).rgb;
        e += t * saturate(dot(gi_basis5_direction(tap, tangent, n), n));
    }
    return e * kGiBasis5TapWeight;
}

// The 5-basis specular half: each tap's radiance through GGX with alpha floored at 0.25, Smith
// visibility with k = (alpha / 2 + 1/2)^2, Schlick on dot(L, H) and the F0 mask (gi_ggx_terms). The
// caller scales it by k_world_ambient_spec, with no share taken by the probe (gi_ambient_basis5).
float3 gi_basis5_specular(float2 uv, int set, float3 n, float4 tangent, float3 v, float roughness, float3 f0) {
    const float base = float(set) * 5.0f;
    const float pi = 3.14159274f;
    const float a = max(roughness * roughness, 0.25f);
    const float a2 = a * a;
    const float k = (a * 0.5f + 0.5f) * (a * 0.5f + 0.5f);
    const float n_dot_v = saturate(dot(n, v));
    const float vis_v = 1.0f / (sqrt(n_dot_v * n_dot_v * (1.0f - k) + k) + n_dot_v);
    const float mask = saturate(f0.r * 333.0f + f0.g * 333.0f + f0.b * 333.0f);
    float3 sum = float3(0.0f, 0.0f, 0.0f);
    [unroll] for (uint tap = 0; tap < 5u; ++tap) {
        const float3 l = gi_basis5_direction(tap, tangent, n);
        const float  n_dot_l = saturate(dot(n, l));
        if (!(n_dot_l > 0.0f)) continue;
        const float3 h = normalize(v + l);
        const float  n_dot_h = saturate(dot(n, h));
        const float  vis_l = 1.0f / (sqrt(n_dot_l * n_dot_l * (1.0f - k) + k) + n_dot_l);
        const float  lobe = (a2 - 1.0f) * n_dot_h * n_dot_h + 1.0f;
        const float  d = a2 / (lobe * lobe * pi);
        const float3 f = f0 + (1.0f - f0) * pow(1.0f - saturate(dot(l, h)), 5.0f);
        const float3 t = gi_lightmap.SampleLevel(lightmap_sampler, float3(uv, base + float(tap)), 0).rgb;
        sum += t * (vis_l * d * vis_v * n_dot_l * mask) * f;
    }
    return sum * kGiBasis5TapWeight;
}

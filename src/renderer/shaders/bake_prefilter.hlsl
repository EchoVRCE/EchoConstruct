// Reflection-probe mips (BAKE design 4.5 step 3): mip m of the cube is the GGX lobe of mip 0 with
// alpha = (m / last_mip)^2, N = V = R, NdotL-weighted, importance-sampled with a fixed Hammersley
// sequence. The source is the capture with a box mip chain, so each sample reads the mip whose texel
// matches its solid angle (filtered importance sampling) and a few hundred samples do not alias.

#define PREFILTER_RS "RootConstants(num32BitConstants=6, b0), DescriptorTable(SRV(t0)), DescriptorTable(UAV(u0)), " \
                     "StaticSampler(s0, filter=FILTER_MIN_MAG_MIP_LINEAR, addressU=TEXTURE_ADDRESS_CLAMP, " \
                     "addressV=TEXTURE_ADDRESS_CLAMP, addressW=TEXTURE_ADDRESS_CLAMP)"

cbuffer Prefilter : register(b0) {
    uint  out_size;
    float alpha;
    uint  sample_count;
    uint  source_size;
    uint  out_face;    // one face, or a strip of one, per dispatch keeps each one short (probe_prefilter.cpp)
    uint  first_row;   // the strip's first texel row
};

TextureCube<float4>      source : register(t0);
RWTexture2DArray<float4> dest : register(u0);
SamplerState             linear_clamp : register(s0);

static const float kPi = 3.14159265f;

// D3D cube order +X, -X, +Y, -Y, +Z, -Z; u right, v down, both in [-1, 1].
float3 face_direction(uint face, float u, float v) {
    switch (face) {
    case 0: return float3(1.0f, -v, -u);
    case 1: return float3(-1.0f, -v, u);
    case 2: return float3(u, 1.0f, v);
    case 3: return float3(u, -1.0f, -v);
    case 4: return float3(u, -v, 1.0f);
    default: return float3(-u, -v, -1.0f);
    }
}

float radical_inverse(uint bits) { return float(reversebits(bits)) * 2.3283064365386963e-10f; }

[RootSignature(PREFILTER_RS)]
[numthreads(8, 8, 1)]
void cs_prefilter(uint3 thread : SV_DispatchThreadID) {
    const uint2 id = uint2(thread.x, thread.y + first_row);
    if (id.x >= out_size || id.y >= out_size) return;
    const float  u = (id.x + 0.5f) / out_size * 2.0f - 1.0f;
    const float  v = (id.y + 0.5f) / out_size * 2.0f - 1.0f;
    const float3 n = normalize(face_direction(out_face, u, v));
    const float3 helper = abs(n.z) < 0.999f ? float3(0.0f, 0.0f, 1.0f) : float3(1.0f, 0.0f, 0.0f);
    const float3 t = normalize(cross(helper, n));
    const float3 b = cross(n, t);

    const float a2 = alpha * alpha;
    const float texel_solid_angle = 4.0f * kPi / (6.0f * source_size * source_size);
    float       source_mips, width, height;
    source.GetDimensions(0, width, height, source_mips);

    float3 sum = 0.0f;
    float  weight = 0.0f;
    for (uint i = 0; i < sample_count; ++i) {
        const float  phi = 2.0f * kPi * (i + 0.5f) / sample_count;
        const float  xi = radical_inverse(i);
        const float  cos_theta = sqrt((1.0f - xi) / (1.0f + (a2 - 1.0f) * xi));
        const float  sin_theta = sqrt(saturate(1.0f - cos_theta * cos_theta));
        const float3 h = t * (sin_theta * cos(phi)) + b * (sin_theta * sin(phi)) + n * cos_theta;
        const float3 l = 2.0f * dot(n, h) * h - n;
        const float  n_dot_l = dot(n, l);
        if (n_dot_l <= 0.0f) continue;
        // With N = V the pdf of L is D(NdotH) / 4.
        const float d_denominator = cos_theta * cos_theta * (a2 - 1.0f) + 1.0f;
        const float pdf = a2 / (kPi * d_denominator * d_denominator) * 0.25f;
        const float sample_solid_angle = 1.0f / (sample_count * pdf + 1e-6f);
        const float lod = clamp(0.5f * log2(sample_solid_angle / texel_solid_angle) + 1.0f, 0.0f, source_mips - 1.0f);
        sum += source.SampleLevel(linear_clamp, l, lod).rgb * n_dot_l;
        weight += n_dot_l;
    }
    dest[uint3(id, out_face)] = float4(weight > 0.0f ? sum / weight : source.SampleLevel(linear_clamp, n, 0.0f).rgb, 1.0f);
}

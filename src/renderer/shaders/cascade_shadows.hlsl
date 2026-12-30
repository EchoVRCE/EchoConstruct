// The sun cascades' moment conversion and blur (orch csm_spec.md B): the caster depth of one cascade,
// rendered at 4x MSAA, becomes Peters' optimized 4-moment quantization (the evsmconvert PS, its msaa
// variant: per sample, then averaged), then the fractional box blur, separable.
// preview_d3d12.cpp binds one SRV and one UAV per dispatch; cascade_term.hlsli reads the result.

Texture2DMS<float, 4>          caster_depth : register(t0);   // raw orthographic depth, linearizedepth 0
Texture2DArray<float4>         blur_source : register(t1);
RWTexture2DArray<unorm float4> moments_out : register(u0);

cbuffer Pass : register(b0) {
    uint  out_slice;
    uint  blur_vertical;   // 0: along x, 1: along y
    uint  blur_radius;     // n: 2n + 1 taps
    float filter_width;    // fs = clamp(shadowfilterscale * filtersize, 1, 9)
};

float4 optimized_moments(float z) {
    const float z2 = z * z;
    const float4 m = float4(z, z2, z2 * z, z2 * z2);
    return float4(dot(m, float4(-2.0722466f, 32.2370377f, -68.5710754f, 39.3703270f)) + 0.035955884f,
                  dot(m, float4(13.7948856f, -59.4683990f, 82.0359726f, -35.3649025f)),
                  dot(m, float4(0.1058777f, -1.9077467f, 9.3496552f, -6.6543489f)),
                  dot(m, float4(9.7924061f, -33.7652092f, 47.9456100f, -23.9728050f)));
}

[numthreads(8, 8, 1)]
void cs_moments(uint3 id : SV_DispatchThreadID) {
    float4 sum = float4(0.0f, 0.0f, 0.0f, 0.0f);
    [unroll] for (uint s = 0u; s < 4u; ++s) sum += optimized_moments(caster_depth.Load(int2(id.xy), s));
    moments_out[uint3(id.xy, out_slice)] = sum * 0.25f;
}

// weight_k = saturate(fs/2 + 0.5 - |k|), divided by fs. Texel Loads: past the edge they read 0, which the
// lookup never reaches (the cascade box keeps (filtersize + 1) / 2 texels of margin).
[numthreads(8, 8, 1)]
void cs_blur(uint3 id : SV_DispatchThreadID) {
    const int2 step = blur_vertical != 0u ? int2(0, 1) : int2(1, 0);
    const int n = int(blur_radius);
    float4 sum = float4(0.0f, 0.0f, 0.0f, 0.0f);
    for (int k = -n; k <= n; ++k) {
        const float w = saturate(filter_width * 0.5f + 0.5f - float(abs(k)));
        sum += w * blur_source.Load(int4(int2(id.xy) + k * step, 0, 0));
    }
    moments_out[uint3(id.xy, out_slice)] = sum / filter_width;
}

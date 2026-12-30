// Compiles ambient_spec_term.hlsli on its own, so the build fails on the term before any pass
// includes it. The blob is not loaded by anything.
#include "../src/renderer/shaders/ambient_spec_term.hlsli"

StructuredBuffer<ProbeBoxRecord> boxes : register(t0);
TextureCubeArray<float4>         cubes : register(t1);
Texture2DArray<float4>           ao0 : register(t2);
Texture2DArray<float4>           ao1 : register(t3);
RWStructuredBuffer<float4>       result : register(u0);
SamplerState                     linear_clamp : register(s0);

[numthreads(64, 1, 1)]
void cs_ambient_spec_check(uint3 id : SV_DispatchThreadID) {
    const float3 world = float3(id.x, 1.0f, 2.0f);
    const float3 n = float3(0.0f, 1.0f, 0.0f);
    const float3 v = normalize(float3(0.3f, 1.0f, 0.2f));
    const float3 r = -v - 2.0f * dot(-v, n) * n;
    const float  occ = ambient_spec_occlusion(ao0.SampleLevel(linear_clamp, float3(0.5f, 0.5f, 0.0f), 0.0f),
                                              ao1.SampleLevel(linear_clamp, float3(0.5f, 0.5f, 0.0f), 0.0f), r,
                                              float3(1.0f, 0.0f, 0.0f), float3(0.0f, 0.0f, 1.0f), n);
    const float3 spec = ambient_specular(cubes, linear_clamp, boxes[id.x & 7u], id.x & 7u, world, n, v, 0.4f,
                                         float3(0.04f, 0.04f, 0.04f), occ, float2(0.8f, 0.2f), float3(1.0f, 1.0f, 1.0f));
    result[id.x] = float4(spec, occ);
}

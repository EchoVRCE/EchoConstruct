// Runs rt_direct over a query list for runtime_direct_tests (CPU twin == HLSL).

#include "runtime_direct_term.hlsli"

struct DirectQuery { float3 p; float dir_occ; float3 n; float pun_occ; float3 v; uint gate; float3 diff; float alpha;
                     float3 f0; float fog_density; float3 eye; uint lpidx; };

StructuredBuffer<RuntimeLight> lights : register(t0);
StructuredBuffer<DirectQuery> queries : register(t1);
RWStructuredBuffer<float4> answers : register(u0);
cbuffer Counts : register(b0) { uint primary_count; uint light_count; uint query_count; uint primary_slot; uint level_slots; uint3 pad; };

[numthreads(64, 1, 1)]
void cs_direct_check(uint3 id : SV_DispatchThreadID) {
    if (id.x >= query_count) return;
    DirectQuery q = queries[id.x];
    RuntimeSurface s;
    s.p = q.p;
    s.n = q.n;
    s.v = q.v;
    s.diff_colour = q.diff;
    s.f0 = q.f0;
    s.alpha = q.alpha;
    const float primary_shadow = primary_count != 0u ? rt_unshadowed_primary(lights[0], q.dir_occ) : 1.0f;
    answers[id.x] = float4(rt_direct(lights, primary_count, light_count, level_slots, s, q.gate, q.lpidx, primary_slot, primary_shadow, q.dir_occ, q.pun_occ, q.eye, q.fog_density), 0.0f);
}

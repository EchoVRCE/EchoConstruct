// Runs bake_sample_light and bake_punctual_factor over a query list for bake_light_tree_tests (CPU == HLSL, C-LT).

#include "bake_lights.hlsli"

struct LightQuery { float3 p; float u0; float3 n; uint law_light; };
struct LightAnswer { uint light; float pdf; float law; uint pad; };

StructuredBuffer<BakeLightNode> light_nodes : register(t0);
StructuredBuffer<BakeEmitter> light_emitters : register(t1);
StructuredBuffer<BakeLight> lights : register(t2);
StructuredBuffer<uint> directional_lights : register(t3);
StructuredBuffer<LightQuery> queries : register(t4);
RWStructuredBuffer<LightAnswer> answers : register(u0);
cbuffer LightCounts : register(b0) { uint node_count; uint directional_count; uint query_count; uint query_first; };

[numthreads(64, 1, 1)]
void cs_light_check(uint3 id : SV_DispatchThreadID) {
    uint q = query_first + id.x;
    if (q >= query_count) return;
    LightQuery query = queries[q];
    BakeLightPick pick = bake_sample_light(light_nodes, node_count, light_emitters, lights, directional_lights,
                                           directional_count, query.p, query.n, query.u0, true);
    LightAnswer answer;
    answer.light = pick.light;
    answer.pdf = pick.pdf;
    answer.law = bake_punctual_factor(lights[query.law_light], query.p);
    answer.pad = 0u;
    answers[q] = answer;
}

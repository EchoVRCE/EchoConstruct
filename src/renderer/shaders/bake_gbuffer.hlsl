// The per-set texel G-buffer (BAKE design 4.3.2; BK3). Every chart triangle is rasterised in
// lightmap-UV space with conservative rasterisation; a texel keeps the triangle that contains its
// centre, else the one covering most of it (SV_Depth carries that rank), and stores the world
// position of its centre clamped into that triangle. The LOD tiers of a prop share one chart: the
// near tier, which players see up close, keeps every texel it touches.
#include "bake_layout.hlsli"

#define GBUFFER_RS "RootConstants(num32BitConstants=4, b0), SRV(t1), SRV(t4), SRV(t7)"
#define PACK_RS "RootConstants(num32BitConstants=4, b0), DescriptorTable(SRV(t0, numDescriptors=3)), UAV(u0)"

struct ChartTri { uint row; uint v0; uint v1; uint v2; uint uv0; uint uv1; uint uv2; uint coarse; };
struct SetConstants { uint size; uint set; uint pad0; uint pad1; };

ConstantBuffer<SetConstants>   setc      : register(b0);
StructuredBuffer<BakeVertex>   vertices  : register(t1);
StructuredBuffer<BakeInstance> instances : register(t4);
StructuredBuffer<ChartTri>     tris      : register(t7);

float2 texel_uv(uint packed) { return float2(packed & 0xFFFFu, packed >> 16) / 65535.0f * (float)setc.size; }
float cross2(float2 a, float2 b) { return a.x * b.y - a.y * b.x; }

[RootSignature(GBUFFER_RS)]
float4 vs_gbuffer(uint vid : SV_VertexID) : SV_Position {
    const ChartTri t = tris[vid / 3];
    const uint c = vid % 3;
    const float2 p = texel_uv(c == 0 ? t.uv0 : (c == 1 ? t.uv1 : t.uv2)) / (float)setc.size;
    return float4(p.x * 2.0f - 1.0f, 1.0f - p.y * 2.0f, 0.5f, 1.0f);
}

// Area of the triangle inside the unit texel whose top-left corner is `lo` (Sutherland-Hodgman).
float covered_area(float2 a, float2 b, float2 c, float2 lo) {
    float2 poly[8], next[8];
    poly[0] = a; poly[1] = b; poly[2] = c;
    uint count = 3;
    [unroll] for (uint edge = 0; edge < 4; ++edge) {
        const uint axis = edge & 1u;
        const float bound = edge < 2 ? lo[axis] : lo[axis] + 1.0f;
        const float side = edge < 2 ? 1.0f : -1.0f;
        uint out_count = 0;
        for (uint i = 0; i < count; ++i) {
            const float2 p = poly[i], q = poly[(i + 1) % count];
            const float dp = (p[axis] - bound) * side, dq = (q[axis] - bound) * side;
            if (dp >= 0.0f) next[out_count++] = p;
            if ((dp >= 0.0f) != (dq >= 0.0f)) next[out_count++] = p + (q - p) * (dp / (dp - dq));
        }
        count = out_count;
        for (uint j = 0; j < count; ++j) poly[j] = next[j];
    }
    float area = 0.0f;
    for (uint k = 0; k < count; ++k) area += cross2(poly[k], poly[(k + 1) % count]);
    return abs(area) * 0.5f;
}

// Barycentrics (w0, w1, w2) of the point of triangle abc closest to p; `inside` when p is in it.
float3 closest_barycentrics(float2 p, float2 a, float2 b, float2 c, out bool inside) {
    const float area = cross2(b - a, c - a);
    const float w1 = cross2(p - a, c - a) / area;
    const float w2 = cross2(b - a, p - a) / area;
    const float w0 = 1.0f - w1 - w2;
    inside = w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f;
    if (inside) return float3(w0, w1, w2);
    float best = 1e30f;
    float3 w = float3(1, 0, 0);
    const float2 v[3] = {a, b, c};
    [unroll] for (uint e = 0; e < 3; ++e) {
        const float2 s = v[e], d = v[(e + 1) % 3] - s;
        const float t = saturate(dot(p - s, d) / max(dot(d, d), 1e-20f));
        const float2 q = s + d * t;
        const float dist = dot(p - q, p - q);
        if (dist < best) {
            best = dist;
            float3 r = float3(0, 0, 0);
            r[e] = 1.0f - t;
            r[(e + 1) % 3] = t;
            w = r;
        }
    }
    return w;
}

float3 xform_point(float m[12], float3 p) {
    return float3(m[0] * p.x + m[1] * p.y + m[2] * p.z + m[3],
                  m[4] * p.x + m[5] * p.y + m[6] * p.z + m[7],
                  m[8] * p.x + m[9] * p.y + m[10] * p.z + m[11]);
}
float3 xform_dir(float m[12], float3 d) {
    return float3(m[0] * d.x + m[1] * d.y + m[2] * d.z,
                  m[4] * d.x + m[5] * d.y + m[6] * d.z,
                  m[8] * d.x + m[9] * d.y + m[10] * d.z);
}

struct GBufferOut {
    float4 pos_instance : SV_Target0;   // world position, TLAS row + 1 (0 = out of chart)
    float4 nrm_size     : SV_Target1;   // world normal, texel world size
    float4 tangent      : SV_Target2;
    float  rank         : SV_Depth;     // less wins: near tier, then centre inside, then larger coverage
};

[RootSignature(GBUFFER_RS)]
GBufferOut ps_gbuffer(float4 position : SV_Position, uint prim : SV_PrimitiveID) {
    const ChartTri t = tris[prim];
    const float2 a = texel_uv(t.uv0), b = texel_uv(t.uv1), c = texel_uv(t.uv2);
    const float uv_area = abs(cross2(b - a, c - a)) * 0.5f;
    if (uv_area < 1e-9f) discard;
    const float2 lo = floor(position.xy);
    const float coverage = covered_area(a, b, c, lo);
    if (coverage <= 0.0f) discard;
    bool inside;
    const float3 w = closest_barycentrics(lo + 0.5f, a, b, c, inside);

    const BakeInstance ins = instances[t.row];
    const BakeVertex v0 = vertices[t.v0], v1 = vertices[t.v1], v2 = vertices[t.v2];
    const float3 p0 = xform_point(ins.world, v0.pos), p1 = xform_point(ins.world, v1.pos),
                 p2 = xform_point(ins.world, v2.pos);
    const float world_area = length(cross(p1 - p0, p2 - p0)) * 0.5f;
    const float3 n = xform_dir(ins.normal_world, v0.nrm * w.x + v1.nrm * w.y + v2.nrm * w.z);
    const float4 tan_obj = v0.tan * w.x + v1.tan * w.y + v2.tan * w.z;
    const float3 tan_world = xform_dir(ins.world, tan_obj.xyz);

    GBufferOut o;
    o.pos_instance = float4(p0 * w.x + p1 * w.y + p2 * w.z, (float)(t.row + 1));
    o.nrm_size = float4(dot(n, n) > 0.0f ? normalize(n) : n, sqrt(world_area / uv_area));
    o.tangent = float4(dot(tan_world, tan_world) > 0.0f ? normalize(tan_world) : tan_world,
                       inside ? v0.tan.w : v0.tan.w + (v0.tan.w < 0.0f ? -2.0f : 2.0f));   // past 1.5: a rim texel, see centre_outside
    o.rank = (t.coarse != 0u ? 0.5f : 0.0f) + (inside ? 0.0f : 0.25f) + 0.25f * (1.0f - saturate(coverage));
    return o;
}

Texture2D<float4>             g_pos_instance : register(t0);
Texture2D<float4>             g_nrm_size     : register(t1);
Texture2D<float4>             g_tangent      : register(t2);
RWStructuredBuffer<BakeTexel> texels_out     : register(u0);

[RootSignature(PACK_RS)]
[numthreads(8, 8, 1)]
void cs_pack_gbuffer(uint2 xy : SV_DispatchThreadID) {
    if (xy.x >= setc.size || xy.y >= setc.size) return;
    const float4 pi = g_pos_instance[xy];
    const float4 ns = g_nrm_size[xy];
    BakeTexel x;
    x.pos = pi.xyz;
    x.instance = (uint)pi.w - 1u;   // 0 -> kNoIndex
    x.nrm = ns.xyz;
    x.world_size = ns.w;
    x.tan = g_tangent[xy];
    texels_out[xy.y * setc.size + xy.x] = x;
}

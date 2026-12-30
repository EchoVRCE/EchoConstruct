// DXR 1.1 inline ray queries for the baker (BAKE design 4.3.3; BK3): ray/TLAS agreement, the rays/s
// probe, and the occlusion tile the scheduler dispatches. Root signature layout is shared by every
// entry here and mirrored by gpu_baker.cpp's root-parameter indices.
#include "bake_layout.hlsli"

#define TRACE_RS "RootConstants(num32BitConstants=8, b0), SRV(t0), SRV(t1), SRV(t2), SRV(t3), SRV(t4), " \
                 "SRV(t5), SRV(t6), UAV(u0), UAV(u1), UAV(u2), UAV(u3)"

struct TraceRay     { float3 origin; float t_min; float3 dir; float t_max; };
struct TraceHit     { float t; uint instance; uint geometry; uint primitive; };
struct SurfacePoint { float3 pos; uint hit; float3 nrm; float pad; };

ConstantBuffer<BakeTileConstants>  tile       : register(b0);
RaytracingAccelerationStructure    scene      : register(t0);
StructuredBuffer<BakeVertex>       vertices   : register(t1);
StructuredBuffer<uint>             indices    : register(t2);
StructuredBuffer<BakeGeometry>     geometries : register(t3);
StructuredBuffer<BakeInstance>     instances  : register(t4);
StructuredBuffer<BakeTexel>        texels     : register(t5);
StructuredBuffer<TraceRay>         rays       : register(t6);
RWStructuredBuffer<TraceHit>       hits       : register(u0);
RWStructuredBuffer<BakeAccum>      accum      : register(u1);
RWStructuredBuffer<SurfacePoint>   points     : register(u2);
RWByteAddressBuffer                counters   : register(u3);

static const uint kNoIndex = 0xFFFFFFFFu;

uint pcg(uint v) {
    const uint s = v * 747796405u + 2891336453u;
    const uint w = ((s >> ((s >> 28u) + 4u)) ^ s) * 277803737u;
    return (w >> 22u) ^ w;
}
float u01(uint h) { return (h >> 8) * (1.0f / 16777216.0f); }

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

void basis(float3 n, out float3 t, out float3 b) {
    const float s = n.z >= 0.0f ? 1.0f : -1.0f;
    const float a = -1.0f / (s + n.z);
    const float c = n.x * n.y * a;
    t = float3(1.0f + s * n.x * n.x * a, s * c, -s * n.x);
    b = float3(c, s + n.y * n.y * a, -n.y);
}
float3 cosine_dir(float3 n, float u0, float u1) {
    float3 t, b;
    basis(n, t, b);
    const float r = sqrt(u0), phi = 6.2831853f * u1;
    return normalize(t * (r * cos(phi)) + b * (r * sin(phi)) + n * sqrt(max(0.0f, 1.0f - u0)));
}

// World position and oriented normal of a TLAS row's triangle at barycentrics (b1, b2).
void surface(uint row, uint geometry_local, uint prim, float b1, float b2, out float3 p, out float3 n) {
    const BakeInstance ins = instances[row];
    const BakeGeometry g = geometries[ins.geometry_base + geometry_local];
    const uint i = g.first_index + prim * 3;
    const BakeVertex v0 = vertices[g.vertex_base + indices[i]];
    const BakeVertex v1 = vertices[g.vertex_base + indices[i + 1]];
    const BakeVertex v2 = vertices[g.vertex_base + indices[i + 2]];
    const float3 p0 = xform_point(ins.world, v0.pos), p1 = xform_point(ins.world, v1.pos),
                 p2 = xform_point(ins.world, v2.pos);
    p = p0 + (p1 - p0) * b1 + (p2 - p0) * b2;
    const float3 face = cross(p1 - p0, p2 - p0);
    const float3 shading = xform_dir(ins.normal_world, v0.nrm * (1 - b1 - b2) + v1.nrm * b1 + v2.nrm * b2);
    n = dot(face, face) > 0.0f ? normalize(face) : float3(0, 0, 1);
    if (dot(n, shading) < 0.0f) n = -n;
}

void count_hits(uint slot, bool hit) {
    const uint lanes = WaveActiveCountBits(hit);
    if (WaveIsFirstLane() && lanes > 0) counters.InterlockedAdd(slot * 4, lanes);
}

// tile.texel_count = ray count
[RootSignature(TRACE_RS)]
[numthreads(64, 1, 1)]
void cs_trace_rays(uint i : SV_DispatchThreadID) {
    if (i >= tile.texel_count) return;
    const TraceRay r = rays[i];
    RayDesc d;
    d.Origin = r.origin; d.TMin = r.t_min; d.Direction = r.dir; d.TMax = r.t_max;
    RayQuery<RAY_FLAG_FORCE_OPAQUE> q;
    q.TraceRayInline(scene, RAY_FLAG_NONE, 0xFF, d);
    q.Proceed();
    TraceHit h;
    if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
        h.t = q.CommittedRayT(); h.instance = q.CommittedInstanceID();
        h.geometry = q.CommittedGeometryIndex(); h.primitive = q.CommittedPrimitiveIndex();
    } else {
        h.t = -1.0f; h.instance = kNoIndex; h.geometry = kNoIndex; h.primitive = kNoIndex;
    }
    hits[i] = h;
}

// tile.texel_count = ray count, tile.sample_first = TLAS rows, tile.flags = seed. A group of 64
// threads shares one triangle, the way neighbouring texels do.
[RootSignature(TRACE_RS)]
[numthreads(64, 1, 1)]
void cs_measure_primary(uint i : SV_DispatchThreadID, uint group : SV_GroupID) {
    if (i >= tile.texel_count) return;
    uint h = pcg(group ^ tile.flags);
    const uint row = h % tile.sample_first;
    const BakeInstance ins = instances[row];
    h = pcg(h);
    const uint geometry_local = h % ins.geometry_count;
    const BakeGeometry g = geometries[ins.geometry_base + geometry_local];
    h = pcg(h);
    const uint prim = h % max(1u, g.index_count / 3);
    uint e = pcg(i ^ tile.flags ^ 0x9E3779B9u);
    const float su = sqrt(u01(e)); e = pcg(e);
    const float v = u01(e); e = pcg(e);
    float3 p, n;
    surface(row, geometry_local, prim, su * (1 - v), su * v, p, n);
    const float u0 = u01(e); e = pcg(e);
    RayDesc d;
    d.Origin = p + n * 1e-3f; d.TMin = 0.0f; d.Direction = cosine_dir(n, u0, u01(e)); d.TMax = 1e4f;
    RayQuery<RAY_FLAG_FORCE_OPAQUE> q;
    q.TraceRayInline(scene, RAY_FLAG_NONE, 0xFF, d);
    q.Proceed();
    SurfacePoint s;
    s.hit = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? 1u : 0u;
    s.pos = d.Origin; s.nrm = n; s.pad = 0.0f;
    if (s.hit != 0) {
        const float2 bary = q.CommittedTriangleBarycentrics();
        surface(q.CommittedInstanceID(), q.CommittedGeometryIndex(), q.CommittedPrimitiveIndex(), bary.x, bary.y,
                s.pos, s.nrm);
        if (dot(s.nrm, d.Direction) > 0.0f) s.nrm = -s.nrm;   // face the incoming ray
    }
    points[i] = s;
    count_hits(0, s.hit != 0);
}

// tile.texel_count = point count, tile.flags = seed. Each thread continues from a random primary
// hit in a uniform hemisphere direction: no coherence between neighbouring threads.
[RootSignature(TRACE_RS)]
[numthreads(64, 1, 1)]
void cs_measure_secondary(uint i : SV_DispatchThreadID) {
    if (i >= tile.texel_count) return;
    uint h = pcg(i ^ tile.flags);
    SurfacePoint s = points[h % tile.texel_count];
    for (uint tries = 0; tries < 4 && s.hit == 0; ++tries) {
        h = pcg(h);
        s = points[h % tile.texel_count];
    }
    if (s.hit == 0) return;
    h = pcg(h);
    const float z = u01(h);
    h = pcg(h);
    const float phi = 6.2831853f * u01(h);
    float3 t, b;
    basis(s.nrm, t, b);
    const float r = sqrt(max(0.0f, 1.0f - z * z));
    RayDesc d;
    d.Origin = s.pos + s.nrm * 1e-3f; d.TMin = 0.0f; d.TMax = 1e4f;
    d.Direction = normalize(t * (r * cos(phi)) + b * (r * sin(phi)) + s.nrm * z);
    RayQuery<RAY_FLAG_FORCE_OPAQUE> q;
    q.TraceRayInline(scene, RAY_FLAG_NONE, 0xFF, d);
    q.Proceed();
    count_hits(1, true);
    count_hits(2, q.CommittedStatus() == COMMITTED_TRIANGLE_HIT);
}

// One tile: texels [texel_first, +texel_count) x samples [sample_first, +sample_count), 8 cosine
// occlusion rays per sample. Samples are added in order, so the sums do not depend on the batch size.
[RootSignature(TRACE_RS)]
[numthreads(64, 1, 1)]
void cs_occlusion_tile(uint t : SV_DispatchThreadID) {
    if (t >= tile.texel_count) return;
    const uint idx = tile.texel_first + t;
    const BakeTexel x = texels[idx];
    const bool first_batch = tile.sample_first == 0;   // the first batch starts the sums: no clear pass
    if (x.instance == kNoIndex) {
        if (first_batch) accum[idx] = (BakeAccum)0;
        return;
    }
    BakeAccum a = (BakeAccum)0;
    if (!first_batch) a = accum[idx];
    const uint rotation = pcg(tile.set * 0x01000193u ^ idx ^ (tile.pass << 28));
    const float2 rot = float2(u01(rotation), u01(pcg(rotation)));
    const float3 origin = x.pos + x.nrm * max(1e-3f, 0.5f * x.world_size);
    for (uint s = tile.sample_first; s < tile.sample_first + tile.sample_count; ++s) {
        for (uint k = 0; k < 8; ++k) {
            const float n = (float)(s * 8 + k);
            const float2 u = frac(0.5f + float2(0.7548776662f, 0.5698402910f) * n + rot);
            RayDesc d;
            d.Origin = origin; d.TMin = 0.0f; d.Direction = cosine_dir(x.nrm, u.x, u.y); d.TMax = 1e4f;
            RayQuery<RAY_FLAG_FORCE_OPAQUE> q;
            q.TraceRayInline(scene, RAY_FLAG_NONE, 0xFF, d);
            q.Proceed();
            if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
                a.dir_occ += 0.125f;
                if (!q.CommittedTriangleFrontFace()) a.inside += 0.125f;
            }
        }
        a.samples += 1.0f;
    }
    accum[idx] = a;
}

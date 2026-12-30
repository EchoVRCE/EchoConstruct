// The visibility pass (BAKE design 4.3.3, packet BK5a): per texel sample one cosine-weighted AO ray
// to the AO radius, one ray to the RuntimeDirOcc light jittered within its angular radius, and one
// ray to the RuntimePunOcc light the policy picks. Samples are added in order, so the sums do not
// depend on the batch size. Accum.bent holds the tangent-frame moments (sum V*x, V*y, V*z, V) of
// the AO rays; the CPU turns them into AO0/AO1.
#include "bake_lights.hlsli"
#include "bake_point_texel.hlsli"

// Candidates one back-face-skipping AO ray may test before it counts as blocked, so no content can
// make a dispatch unbounded.
static const uint kMaxAlphaCandidates = 256u;

#define VIS_RS "RootConstants(num32BitConstants=8, b0), RootConstants(num32BitConstants=12, b1), SRV(t0), " \
               "SRV(t5), SRV(t7), UAV(u1), SRV(t8), SRV(t4), SRV(t1), SRV(t2), SRV(t3), SRV(t6)"

// Mirrors render::bake::VisibilityConstants.
struct VisibilityConstants {
    uint dirocc_light;       // index into lights, kNoIndex: no routed sun, DirOcc = 1
    uint sun_mask;           // TLAS instance mask of the sun ray's occluders; 0: nothing occludes
    float cos_sun_radius;
    float ao_radius;
    uint punocc_policy;      // PunOccPolicy
    uint light_count;
    uint flags;
    uint seed;
    float light_clearance;   // PunOcc rays stop this far short of the light: its own fixture does not shadow it
    uint pad0, pad1, pad2;
};

ConstantBuffer<BakeTileConstants>   tile    : register(b0);
ConstantBuffer<VisibilityConstants> vis     : register(b1);
RaytracingAccelerationStructure     scene   : register(t0);
StructuredBuffer<BakeTexel>         texels  : register(t5);
StructuredBuffer<BakeLight>         lights  : register(t7);
RWStructuredBuffer<BakeAccum>       accum   : register(u1);
StructuredBuffer<BakePointSample>   point_samples : register(t8);
StructuredBuffer<BakeInstance>      instances : register(t4);
StructuredBuffer<BakeVertex>        vertices  : register(t1);
StructuredBuffer<uint>              indices   : register(t2);
StructuredBuffer<BakeGeometry>      geometries : register(t3);
StructuredBuffer<uint>              geometry_bits : register(t6);
static const uint kGeometryPassesLight = 1u;   // bakes::passes_light: stops no ray
static const uint kGeometryTwoSided = 2u;
static const float kBackReach = 4.0f;   // metres an AO ray looks for the back of a face; a front shades within ao_radius only

#include "bake_facing.hlsli"

// Additive geometry and geometry the engine keeps out of its shadow maps occlude no channel.
bool passes_light(uint row, uint geometry_local) {
    return (geometry_bits[instances[row].geometry_base + geometry_local] & kGeometryPassesLight) != 0u;
}

bool two_sided(uint row, uint geometry_local) {
    return (geometry_bits[instances[row].geometry_base + geometry_local] & kGeometryTwoSided) != 0u;
}

// A texel on a coarse LOD tier (a row that occludes nothing) sees through the back faces of its own
// placement, as in the GI pass (bake_transport.hlsli): the near tier would bury it where it stands
// proud of the coarse shell, while its front faces still occlude. A texel of an added placement sees
// through the back faces of single-sided geometry, as in the GI pass.
static uint g_skip_owner = kBakeNoIndex;
static bool g_pass_single_sided_backs = false;
bool skipped(uint row, uint geometry_local, uint prim, float2 bary, float3 dir) {
    const bool own = g_skip_owner != kBakeNoIndex && instances[row].owner == g_skip_owner;
    const bool single_sided = g_pass_single_sided_backs && !two_sided(row, geometry_local);
    return (own || single_sided) && !meets_front(row, geometry_local, prim, bary, dir);
}

static const uint kLightPunOccChannel = 1u << 17;   // gpu::kLightPunOccChannel: a light the PunOcc channel can hold
static const uint kPolicyUnion = 1u;            // PunOccPolicy::UnionOfRouted
static const uint kFlagBackFacesLit = 1u;       // the sun ray is skipped where N.l <= 0: DirOcc = 1
static const uint kFlagObscurance = 2u;         // an AO hit at t counts t / ao_radius visible
static const uint kFlagLiftedOrigins = 8u;      // gpu::kVisibilityLiftedOrigins
static const uint kFlagAoCullBackFaces = 4u;    // AO rays pass through back faces (single-sided occluders)
static const uint kMaxReachingLights = 16u;

uint pcg(uint v) {
    const uint s = v * 747796405u + 2891336453u;
    const uint w = ((s >> ((s >> 28u) + 4u)) ^ s) * 277803737u;
    return (w >> 22u) ^ w;
}
float u01(uint h) { return (h >> 8) * (1.0f / 16777216.0f); }
float2 rotation(uint h) { return float2(u01(h), u01(pcg(h))); }

void basis(float3 n, out float3 t, out float3 b) {
    const float s = n.z >= 0.0f ? 1.0f : -1.0f;
    const float a = -1.0f / (s + n.z);
    const float c = n.x * n.y * a;
    t = float3(1.0f + s * n.x * n.x * a, s * c, -s * n.x);
    b = float3(c, s + n.y * n.y * a, -n.y);
}

// The texel's tangent frame as the 5-slice shaders build it (B = cross(N, T) * w), Gram-Schmidt on
// the interpolated tangent; a texel without a tangent gets a frame from its normal alone.
void tangent_frame(BakeTexel x, out float3 t, out float3 b) {
    const float3 along = x.tan.xyz - x.nrm * dot(x.nrm, x.tan.xyz);
    if (dot(along, along) < 1e-12f) {
        basis(x.nrm, t, b);
        return;
    }
    t = normalize(along);
    b = cross(x.nrm, t) * (x.tan.w < 0.0f ? -1.0f : 1.0f);
}

// Distance to the AO ray's first hit, or -1 when it escapes; `back` when that hit is the back of a
// one-sided face. The instances disable culling, so skipping back faces is done here, one candidate at a time.
float ao_hit(RayDesc d, bool skip_back_faces, out bool back) {
    back = false;
    const bool every_candidate = skip_back_faces || g_skip_owner != kBakeNoIndex || g_pass_single_sided_backs;
    RayQuery<RAY_FLAG_NONE> q;
    q.TraceRayInline(scene, every_candidate ? RAY_FLAG_FORCE_NON_OPAQUE : RAY_FLAG_NONE, 0xFF, d);
    uint candidates = 0u;
    while (q.Proceed()) {
        if (++candidates > kMaxAlphaCandidates) {
            q.Abort();
            return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? q.CommittedRayT() : 0.0f;
        }
        if (passes_light(q.CandidateInstanceID(), q.CandidateGeometryIndex())
            || skipped(q.CandidateInstanceID(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex(),
                       q.CandidateTriangleBarycentrics(), d.Direction))
            continue;
        if (!skip_back_faces || q.CandidateTriangleFrontFace()) q.CommitNonOpaqueTriangleHit();
    }
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return -1.0f;
    const uint row = q.CommittedInstanceID(), geometry_local = q.CommittedGeometryIndex();
    back = !two_sided(row, geometry_local)
           && !meets_front(row, geometry_local, q.CommittedPrimitiveIndex(), q.CommittedTriangleBarycentrics(), d.Direction);
    return q.CommittedRayT();
}

// Where sample `jitter` of the texel's footprint starts its rays: the point of the footprint it names, or
// where the surface's own neighbourhood stops the way there from the texel's centre. The origin stays on
// the centre's side of a crease, a wall or a plate lying on the surface, as a texel the plate buries must.
static const float kOriginLift = 1.0e-3f;   // bake_transport.hlsli kRayOffset
float3 footprint_origin(float3 centre, float3 across) {
    const float reach = length(across);
    if (!(reach > 0.0f)) return centre;
    RayDesc d;
    d.Origin = centre; d.TMin = 0.0f; d.Direction = across / reach; d.TMax = reach;
    bool back;
    const float hit_t = ao_hit(d, false, back);
    return hit_t < 0.0f ? centre + across : centre + d.Direction * max(0.0f, hit_t - kOriginLift);
}

bool visible(float3 origin, float3 dir, float t_max, uint mask, uint4 fixtures) {
    RayDesc d;
    d.Origin = origin; d.TMin = 0.0f; d.Direction = dir; d.TMax = t_max;
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> q;
    const bool every_candidate = g_skip_owner != kBakeNoIndex || g_pass_single_sided_backs || fixtures.x != kBakeNoIndex;
    q.TraceRayInline(scene, every_candidate ? RAY_FLAG_FORCE_NON_OPAQUE : RAY_FLAG_NONE, mask, d);
    while (q.Proceed())
        if (!passes_light(q.CandidateInstanceID(), q.CandidateGeometryIndex())
            && !skipped(q.CandidateInstanceID(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex(),
                        q.CandidateTriangleBarycentrics(), dir)
            && !housing_passes(fixtures, q.CandidateInstanceID(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex(),
                               q.CandidateTriangleBarycentrics(), dir))
            q.CommitNonOpaqueTriangleHit();
    return q.CommittedStatus() != COMMITTED_TRIANGLE_HIT;
}

// The strength of a PunOcc light at p: its law times its colour weight times N.l; 0 out of reach.
float punocc_strength(BakeLight l, float3 p, float3 n) {
    if ((l.bits & kLightPunOccChannel) == 0u) return 0.0f;
    const float3 v = l.pos - p;
    const float d2 = dot(v, v);
    if (d2 <= kBakeMinDistance2) return 0.0f;
    const float n_dot_l = dot(n, v) * rsqrt(d2);
    if (n_dot_l <= 0.0f) return 0.0f;
    return max(0.0f, bake_punctual_factor(l, p)) * bake_light_weight(l) * n_dot_l;
}

void store_visibility(uint idx, BakeAccum a) {
    accum[idx].bent = a.bent;
    accum[idx].dir_occ = a.dir_occ;
    accum[idx].pun_occ = a.pun_occ;
    accum[idx].samples = a.samples;
    accum[idx].inside = a.inside;
}

// The lights whose PunOcc a surface at `pos` facing `n` records: every one that reaches it, or the strongest.
uint reaching_lights(float3 pos, float3 n, inout uint reaching[kMaxReachingLights]) {
    uint count = 0;
    float best = 0.0f;
    for (uint i = 0; i < vis.light_count; ++i) {
        const float strength = punocc_strength(lights[i], pos, n);
        if (strength <= 0.0f) continue;
        if (vis.punocc_policy == kPolicyUnion) {
            if (count < kMaxReachingLights) reaching[count++] = i;
        } else if (strength > best) {
            best = strength;
            reaching[0] = i;
            count = 1;
        }
    }
    return count;
}

[RootSignature(VIS_RS)]
[numthreads(64, 1, 1)]
void cs_visibility_tile(uint t : SV_DispatchThreadID) {
    if (t >= tile.texel_count) return;
    const uint idx = tile.texel_first + t;
    const BakeTexel x = texels[idx];
    // The first batch starts the sums: no clear pass. Only the visibility fields are touched, so a GI run
    // may share the accumulators (Accum::sh is the GI kernel's).
    const bool first_batch = tile.sample_first == 0;
    if (x.instance == kBakeNoIndex) {
        if (first_batch) store_visibility(idx, (BakeAccum)0);
        return;
    }
    if ((instances[x.instance].flags & kBakeInstanceOccluder) == 0u) g_skip_owner = instances[x.instance].owner;
    g_pass_single_sided_backs = (instances[x.instance].flags & kBakeInstanceNew) != 0u;
    BakeAccum a = (BakeAccum)0;
    if (!first_batch) {
        a.bent = accum[idx].bent;
        a.dir_occ = accum[idx].dir_occ;
        a.pun_occ = accum[idx].pun_occ;
        a.samples = accum[idx].samples;
        a.inside = accum[idx].inside;
    }

    float3 tangent, bitangent;
    tangent_frame(x, tangent, bitangent);
    float3 n = x.nrm, pos = x.pos;
    const bool lifted = (vis.flags & kFlagLiftedOrigins) != 0u;
    const float lift = lifted ? max(kOriginLift, 0.5f * abs(x.world_size)) : kOriginLift;
    const float3 surface = pos + n * lift;
    const bool point_texel = is_point_texel(x);

    uint reaching[kMaxReachingLights];
    uint reach_count = reaching_lights(pos, n, reaching);

    const bool has_sun = vis.dirocc_light != kBakeNoIndex;
    float3 to_sun = float3(0, 0, 1), sun_t = float3(1, 0, 0), sun_b = float3(0, 1, 0);
    if (has_sun) {
        to_sun = -normalize(lights[vis.dirocc_light].dir);
        basis(to_sun, sun_t, sun_b);
    }
    const bool sun_mask_on = has_sun && vis.sun_mask != 0;
    bool sun_traced = sun_mask_on && !((vis.flags & kFlagBackFacesLit) != 0 && dot(n, to_sun) <= 0.0f);

    const uint h = pcg(tile.set * 0x01000193u ^ idx ^ (tile.pass << 28) ^ pcg(vis.seed));
    const float2 rot_ao = rotation(h), rot_sun = rotation(pcg(h ^ 0x68E31DA4u)),
                 rot_origin = rotation(pcg(h ^ 0xB5297A4Du));
    for (uint s = tile.sample_first; s < tile.sample_first + tile.sample_count; ++s) {
        // R2 in 32-bit fixed point, as in bake_gi.hlsl: a float product keeps only ~6 fraction bits by s = 2^18.
        const uint2 r2_fixed = uint2(3242174889u, 2447445414u) * s + 0x80000000u;
        const float2 r2 = float2(r2_fixed >> 8) * (1.0f / 16777216.0f);
        float3 origin;
        if (point_texel) {
            // the sample's own surface point, which spreads the samples over the texel's surface
            const BakePointSample p = point_sample(point_samples, x, s);
            pos = p.pos;
            n = p.nrm;
            basis(n, tangent, bitangent);
            origin = pos + n * lift;
            reach_count = reaching_lights(pos, n, reaching);
            sun_traced = sun_mask_on && !((vis.flags & kFlagBackFacesLit) != 0 && dot(n, to_sun) <= 0.0f);
        } else {
            // one origin per sample, spread over the texel's footprint
            const float2 jitter = frac(r2 + rot_origin) - 0.5f;
            const float3 across = (tangent * jitter.x + bitangent * jitter.y) * x.world_size;
            origin = lifted ? surface + across : footprint_origin(surface, across);
        }

        const float2 u = frac(r2 + rot_ao);
        const float radial = sqrt(u.x), phi = 6.2831853f * u.y;
        const float3 local = float3(radial * cos(phi), radial * sin(phi), sqrt(max(0.0f, 1.0f - u.x)));
        const float3 dir = normalize(tangent * local.x + bitangent * local.y + n * local.z);
        RayDesc d;
        d.Origin = origin; d.TMin = 0.0f; d.Direction = dir; d.TMax = max(vis.ao_radius, kBackReach);
        bool back;
        const float hit_t = ao_hit(d, (vis.flags & kFlagAoCullBackFaces) != 0, back);
        if (hit_t >= 0.0f) {
            // As in the original's AO, a back is dark whatever its distance: the sample looks out from inside something.
            if (back) a.inside += 1.0f;
            else if ((vis.flags & kFlagObscurance) != 0 || hit_t >= vis.ao_radius) {
                const float w = saturate(hit_t / vis.ao_radius);
                a.bent += float4(local * w, w);
            }
        } else {
            a.bent += float4(local, 1.0f);
        }

        if (!sun_traced) {
            a.dir_occ += 1.0f;
        } else {
            const float2 c = frac(r2 + rot_sun);
            const float cos_theta = 1.0f - c.x * (1.0f - vis.cos_sun_radius);
            const float sin_theta = sqrt(max(0.0f, 1.0f - cos_theta * cos_theta));
            const float psi = 6.2831853f * c.y;
            const float3 sun_dir = normalize(sun_t * (sin_theta * cos(psi)) + sun_b * (sin_theta * sin(psi))
                                             + to_sun * cos_theta);
            if (visible(origin, sun_dir, 1e5f, vis.sun_mask, (uint4)kBakeNoIndex)) a.dir_occ += 1.0f;
        }

        if (reach_count > 0) {
            float lit = 0.0f;
            for (uint k = 0; k < reach_count && lit == 0.0f; ++k) {
                const BakeLight l = lights[reaching[k]];
                const float3 v = l.pos - origin;
                const float dist = length(v);
                const float clearance = max(vis.light_clearance, bake_near_window(l, -v / dist));
                if (visible(origin, v / dist, max(0.0f, dist - clearance), 0xFF, l.fixtures)) lit = 1.0f;
            }
            a.pun_occ += lit;
        }
        a.samples += 1.0f;
    }
    store_visibility(idx, a);
}

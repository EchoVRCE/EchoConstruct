// The irradiance-volume pass (BAKE design 4.4, BK8b): per volume probe, sphere samples of the same
// transport the GI pass integrates (indirect and ambient; direct from lights routed InGi),
// summed as world-space SH9 into BakeAccum.sh, plus the probe's dead-test count and its two baked
// shadow terms. A probe is a BakeTexel with pos = the probe, instance = its volume, no normal, and
// world_size its sky occlusion range: kAoRadius inside the level's visibility volumes, the level's
// outside_sky_range outside them, where 0 lets the sky reach a probe only along rays that leave the level
// and -1 only by way of the surfaces its paths meet (arena's backstage is open space, dark in stock; dyson's
// open space is lit, occluded at 16 m).
//
// BakeAccum as this pass leaves it: sh = sum of L * Y * 4 pi; bent.x = the dead test's rays (the first
// kDeadTestRays samples, along fixed directions) whose first hit is a back face;
// dir_occ = visible rays to the volume's directional light (all visible without one); pun_occ =
// visible rays to its shadow light (none visible without one); samples.

#include "bake_transport.hlsli"

#define VOLUME_RS "RootConstants(num32BitConstants=8, b0), RootConstants(num32BitConstants=12, b1), SRV(t0), " \
                  "SRV(t1), SRV(t2), SRV(t3), SRV(t4), SRV(t5), SRV(t6), SRV(t7), SRV(t8), SRV(t9), SRV(t10), " \
                  "SRV(t11), SRV(t12), UAV(u0), SRV(t13), SRV(t14), SRV(t15), SRV(t16), SRV(t17), " \
                  "RootConstants(num32BitConstants=2, b2), SRV(t18), SRV(t19)"

// Mirrors bakes::kDeadTestRays.
static const uint kDeadTestRays = 256u;
// A probe is no surface and has no LightMaskBitFlags: every light the transport carries reaches it.
static const uint kProbeLightMask = 0xFFFFu;

// Mirrors render::bake::VolumePassConstants.
struct VolumePassConstants {
    float cos_sun_radius;
    float light_clearance;   // shadow-light rays stop this far short of it (render::bake::kPunOccLightClearance)
};

// Per volume: x = directional light (index into lights), y = shadow light, z = TLAS mask of the
// directional ray's occluders; kBakeNoIndex / 0 when the volume has none.
ConstantBuffer<BakeTileConstants>   tile          : register(b0);   // flags = seed, pass = 2
ConstantBuffer<VolumePassConstants> volume_pass   : register(b2);
StructuredBuffer<BakeTexel>         probes        : register(t5);
StructuredBuffer<uint4>             volume_lights : register(t18);
RWStructuredBuffer<BakeAccum>       accum         : register(u0);


float3 uniform_sphere_dir(float u0, float u1) {
    const float z = 1.0f - 2.0f * u0;
    const float r = sqrt(max(0.0f, 1.0f - z * z));
    const float phi = 2.0f * kPi * u1;
    return float3(r * cos(phi), r * sin(phi), z);
}

bool visible_masked(float3 origin, float3 dir, float t_max, uint mask, uint4 fixtures = (uint4)kBakeNoIndex) {
    RayDesc d;
    d.Origin = origin; d.TMin = 0.0f; d.Direction = dir; d.TMax = t_max;
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> q;
    q.TraceRayInline(scene, fixtures.x != kBakeNoIndex ? RAY_FLAG_FORCE_NON_OPAQUE : RAY_FLAG_NONE, mask, d);
    uint candidates = 0u;
    while (q.Proceed()) {
        if (++candidates > kMaxAlphaCandidates) {
            q.Abort();
            return false;
        }
        if (!housing_passes(fixtures, q.CandidateInstanceID(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex(),
                            q.CandidateTriangleBarycentrics(), dir)
            && candidate_blocks(q.CandidateInstanceID(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex(),
                                q.CandidateTriangleBarycentrics()))
            q.CommitNonOpaqueTriangleHit();
    }
    return q.CommittedStatus() != COMMITTED_TRIANGLE_HIT;
}

// A direction within the sun's angular radius of `axis`, uniform in solid angle.
float3 cone_dir(float3 axis, float3 t, float3 b, float2 c) {
    const float cos_theta = 1.0f - c.x * (1.0f - volume_pass.cos_sun_radius);
    const float sin_theta = sqrt(max(0.0f, 1.0f - cos_theta * cos_theta));
    const float psi = 2.0f * kPi * c.y;
    return normalize(t * (sin_theta * cos(psi)) + b * (sin_theta * sin(psi)) + axis * cos_theta);
}

void add_sh(inout float sh[27], float3 l, float3 dir) {
    float y[9];
    sh9_basis(dir, y);
    [unroll] for (uint k = 0; k < 9; ++k) {
        sh[k * 3 + 0] += l.x * y[k];
        sh[k * 3 + 1] += l.y * y[k];
        sh[k * 3 + 2] += l.z * y[k];
    }
}

// Samples are added to the sums one at a time in order, so the bytes do not depend on the batch size.
[RootSignature(VOLUME_RS)]
[numthreads(64, 1, 1)]
void cs_volume_tile(uint t : SV_DispatchThreadID) {
    if (t >= tile.texel_count) return;
    const uint idx = tile.texel_first + t;
    const BakeTexel x = probes[idx];
    BakeAccum a;
    [unroll] for (uint k = 0; k < 27; ++k) a.sh[k] = 0.0f;
    a.bent = 0.0f;
    a.dir_occ = 0.0f;
    a.pun_occ = 0.0f;
    a.samples = 0.0f;
    a.inside = 0.0f;
    a.pad = 0.0f;
    if (x.instance == kBakeNoIndex) {
        if (tile.sample_first == 0) accum[idx] = a;
        return;
    }
    if (tile.sample_first != 0) a = accum[idx];

    const uint4 vl = volume_lights[x.instance];
    float3 to_sun = float3(0.0f, 0.0f, 1.0f), sun_t = float3(1.0f, 0.0f, 0.0f), sun_b = float3(0.0f, 1.0f, 0.0f);
    const bool has_sun = vl.x != kBakeNoIndex && vl.z != 0u;
    if (has_sun) {
        to_sun = -normalize(lights[vl.x].dir);
        basis(to_sun, sun_t, sun_b);
    }
    const bool has_light = vl.y != kBakeNoIndex;
    const bool light_directional = has_light && (lights[vl.y].bits & 0xFFu) == 2u;
    float3 light_pos = 0.0f, to_light = float3(0.0f, 0.0f, 1.0f), light_t = float3(1.0f, 0.0f, 0.0f),
           light_b = float3(0.0f, 1.0f, 0.0f);
    if (light_directional) {
        to_light = -normalize(lights[vl.y].dir);
        basis(to_light, light_t, light_b);
    } else if (has_light) {
        light_pos = lights[vl.y].pos;
    }

    const uint seed = tile.flags * 0x9E3779B9u;
    const uint rotation = pcg(idx ^ (tile.pass << 28) ^ seed);
    const float2 rot = float2(u01(rotation), u01(pcg(rotation)));
    const float2 rot_sun = float2(u01(pcg(rotation ^ 0x68E31DA4u)), u01(pcg(rotation ^ 0x1B56C4E9u)));
    const float2 rot_light = float2(u01(pcg(rotation ^ 0x2C1B3C6Du)), u01(pcg(rotation ^ 0x297A2D39u)));
    const bool direct_at_probe = (transport.flags & kTransportDirectAtTexel) != 0u;
    for (uint s = tile.sample_first; s < tile.sample_first + tile.sample_count; ++s) {
        Rng rng;
        rng.state = pcg(idx ^ pcg(s ^ seed));
        // R2 in 32-bit fixed point, as in bake_gi.hlsl: a float product keeps only ~6 fraction bits by s = 2^18.
        const uint2 r2_fixed = uint2(3242174889u, 2447445414u) * s + 0x80000000u;
        const float2 r2 = float2(r2_fixed >> 8) * (1.0f / 16777216.0f);
        if (direct_at_probe) {
            // A probe has no normal: NEE about a random one reaches half the directions, so twice
            // the delivered irradiance is unbiased for the sphere.
            const float3 n = uniform_sphere_dir(next_u(rng), next_u(rng));
            float3 to_light;
            const float3 e = sample_direct(x.pos, n, next_u(rng), kDirectAtTexel, kProbeLightMask, to_light);
            add_sh(a.sh, 2.0f * e, to_light);
        }
        const float2 u = frac(r2 + rot);
        const float3 dir = uniform_sphere_dir(u.x, u.y);
        bool back_face;
        const float3 l = incident_radiance_seen(x.pos, 0.0f, dir, 1.0f / (4.0f * kPi), tile.bounces, x.world_size, rng, back_face)
                         * (4.0f * kPi);
        add_sh(a.sh, l, dir);
        // The dead test reads its own fixed directions, the same in every bake of the probe whatever its seed
        // and sample count: from the transport's rays a probe near the threshold flips between bakes.
        if (s < kDeadTestRays) {
            const float3 test_dir = uniform_sphere_dir(r2.x, r2.y);
            const Hit h = trace_nearest(x.pos, test_dir);
            if (h.found && !shade(h, test_dir).front) a.bent.x += 1.0f;
        }
        if (emissive_nee_on()) {
            float3 to_emitter;
            const float3 e = sample_emissive(x.pos, 0.0f, kPathSphere, rng, to_emitter);
            if ((transport.flags & kTransportNeeDropped) == 0u) add_sh(a.sh, e, to_emitter);
        }

        float sun = 1.0f;
        if (has_sun) sun = visible_masked(x.pos, cone_dir(to_sun, sun_t, sun_b, frac(r2 + rot_sun)), kFarRay, vl.z) ? 1.0f : 0.0f;
        a.dir_occ += sun;

        float lit = 0.0f;
        if (light_directional) {
            lit = visible_masked(x.pos, cone_dir(to_light, light_t, light_b, frac(r2 + rot_light)), kFarRay, 0xFF) ? 1.0f : 0.0f;
        } else if (has_light) {
            const float3 v = light_pos - x.pos;
            const float dist = length(v);
            const bool reached = bake_punctual_factor(lights[vl.y], x.pos) > 0.0f;
            const float clearance = max(volume_pass.light_clearance, bake_near_window(lights[vl.y], -v / dist));
            lit = reached && (dist <= clearance
                              || visible_masked(x.pos, v / dist, dist - clearance, 0xFF, lights[vl.y].fixtures)) ? 1.0f : 0.0f;
        }
        a.pun_occ += lit;
        a.samples += 1.0f;
    }
    accum[idx] = a;
}

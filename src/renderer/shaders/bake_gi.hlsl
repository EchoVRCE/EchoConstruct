// The GI pass (BAKE design 4.3.3, BK5b): per lightmap texel, the incident radiance of indirect light
// and the ambient sky as world-space SH9 per channel, summed over samples into BakeAccum.sh. Direct
// light reaches the texel only from lights routed InGi; Runtime* lights (every light under BK6a's
// routing) are applied by the game and enter only through a bounce, and only with bounce_in_gi (the
// light tree holds exactly the bounce set). The other accumulator fields belong to the visibility
// pass and are left as they are.

#include "bake_point_texel.hlsli"
#include "bake_transport.hlsli"

#define GI_RS "RootConstants(num32BitConstants=8, b0), RootConstants(num32BitConstants=12, b1), SRV(t0), " \
              "SRV(t1), SRV(t2), SRV(t3), SRV(t4), SRV(t5), SRV(t6), SRV(t7), SRV(t8), SRV(t9), SRV(t10), " \
              "SRV(t11), SRV(t12), UAV(u0), SRV(t13), SRV(t14), SRV(t15), SRV(t16), SRV(t17), SRV(t18), UAV(u1), SRV(t19)"

ConstantBuffer<BakeTileConstants> tile   : register(b0);   // flags = seed, pass = 1
StructuredBuffer<BakeTexel>       texels : register(t5);
RWStructuredBuffer<BakeAccum>     accum  : register(u0);
StructuredBuffer<BakePointSample> point_samples : register(t18);
#ifndef BAKE_TAG
RWStructuredBuffer<BakeDirectAccum> direct : register(u1);   // the emitter share of accum.sh, its moments, and back-face first hits
#endif

// The old firefly clamp, now only a tests' must-fail (kTransportFireflyClamp): a path sample over this many
// times the texel's running mean of the bounce share was scaled down to that bound. That depends on the
// other samples, so it is neither linear in the sources nor unbiased, and it darkened small bright emitters.
static const uint kTransportFireflyClamp = 64u;
static const float kFireflyBound = 10.0f;
static const uint kFireflyWarmup = 64u;
static const float kSh9Y0 = 0.282095f;   // sh9_basis y[0]

float luminance(float3 c) { return dot(c, float3(0.2126f, 0.7152f, 0.0722f)); }

// E at n per unit radiance from direction y (sh9_basis): the cosine lobe's SH9 weights, the linear map the
// CPU's sh9_irradiance applies to the accumulated SH.
float sh9_e_weight(float y[9], float3 n) {
    const float band1 = 0.488603f * (y[1] * n.y + y[2] * n.z + y[3] * n.x);
    const float band2 = 1.092548f * (y[4] * n.x * n.y + y[5] * n.y * n.z + y[7] * n.x * n.z) +
                        0.315392f * y[6] * (3.0f * n.z * n.z - 1.0f) + 0.546274f * y[8] * (n.x * n.x - n.y * n.y);
    return kPi * 0.282095f * y[0] + 2.0f * kPi / 3.0f * band1 + kPi / 4.0f * band2;
}

void add_sh(inout float sh[27], float3 c, float y[9]) {
    [unroll] for (uint k = 0; k < 9; ++k) {
        sh[k * 3 + 0] += c.x * y[k];
        sh[k * 3 + 1] += c.y * y[k];
        sh[k * 3 + 2] += c.z * y[k];
    }
}

// Samples are added to the sums one at a time in order, so the bytes do not depend on the batch size.
[RootSignature(GI_RS)]
[numthreads(64, 1, 1)]
void cs_gi_tile(uint t : SV_DispatchThreadID) {
    if (t >= tile.texel_count) return;
#ifdef BAKE_TAG
    // One thread per sampled texel, so a sparse sample fills whole waves: tag_out's header lists slot -> texel.
    const uint tag_slot = tile.texel_first + t;
    const uint idx = tag_out[tag_slot];
#else
    const uint idx = tile.texel_first + t;
#endif
    const BakeTexel x = texels[idx];
    float sh[27], sh_direct[27];
    [unroll] for (uint k = 0; k < 27; ++k) sh[k] = sh_direct[k] = 0.0f;
    float back_hits = 0.0f, dc_lum = 0.0f, dc_lum_sq = 0.0f;
    if (x.instance == kBakeNoIndex) {
        if (tile.sample_first == 0) {
            [unroll] for (uint k = 0; k < 27; ++k) accum[idx].sh[k] = 0.0f;
#ifndef BAKE_TAG
            [unroll] for (uint k = 0; k < 27; ++k) direct[idx].sh[k] = 0.0f;
            direct[idx].back_hits = direct[idx].dc_lum = direct[idx].dc_lum_sq = 0.0f;
#endif
        }
        return;
    }
    if (tile.sample_first != 0) {
        [unroll] for (uint k = 0; k < 27; ++k) sh[k] = accum[idx].sh[k];
#ifndef BAKE_TAG
        [unroll] for (uint k = 0; k < 27; ++k) sh_direct[k] = direct[idx].sh[k];
        back_hits = direct[idx].back_hits;
        dc_lum = direct[idx].dc_lum;
        dc_lum_sq = direct[idx].dc_lum_sq;
#endif
    }
#ifdef BAKE_TAG
    // tile.pass = words per slot (3 per source), tile.set = the first material source.
    g_tag_base = kBakeTagHeader + tag_slot * tile.pass;
    g_tag_material_base = tile.set;
    const bool any_light = transport.node_count + transport.directional_count > 0u;
#endif
    const uint owner = (instances[x.instance].flags & kBakeInstanceOccluder) == 0u ? instances[x.instance].owner : kBakeNoIndex;
    const bool added = (instances[x.instance].flags & kBakeInstanceNew) != 0u;
    const uint seed = tile.flags * 0x9E3779B9u;
    const uint rotation = pcg(tile.set * 0x01000193u ^ idx ^ (tile.pass << 28) ^ seed);
    const float2 rot = float2(u01(rotation), u01(pcg(rotation)));
    const float light_rot = u01(pcg(pcg(rotation)));
    const bool point_texel = is_point_texel(x);
    const float offset = max(kRayOffset, 0.5f * abs(x.world_size));
    float3 nrm = x.nrm;
    const float3 surface = x.pos + nrm * offset;
    float3 tangent, bitangent;
    basis(nrm, tangent, bitangent);
    float3 origin = surface;
    const bool direct_at_texel = (transport.flags & kTransportDirectAtTexel) != 0u;
    for (uint s = tile.sample_first; s < tile.sample_first + tile.sample_count; ++s) {
        Rng rng;
        rng.state = pcg(idx ^ pcg(s ^ seed));
        if (point_texel) {
            const BakePointSample p = point_sample(point_samples, x, s);
            nrm = p.nrm;
            origin = p.pos + nrm * offset;
        } else {
            // one origin per sample, uniform over the texel's footprint, as the visibility passes do:
            // a centre-only origin steps a shadow edge texel by texel
            const float2 jitter = float2(next_u(rng), next_u(rng)) - 0.5f;
            origin = surface + (tangent * jitter.x + bitangent * jitter.y) * abs(x.world_size);
        }
        float y[9];
        float3 sample_emitted = 0.0f;   // this sample's emitter share; Y0 is constant, so DC = this * Y0
        g_skip_owner = owner;
        g_pass_single_sided_backs = added;
        // The texel's draws step evenly (golden ratio) through its lights' shares, so each light gets its count
        // of samples to within a few, not by chance.
        const float light_u = frac(float((2654435769u * s) >> 8) * (1.0f / 16777216.0f) + light_rot);
#ifdef BAKE_TAG
        // Every light's direct term is tagged, InGi or not: the fit decides whether stock baked it. Only an
        // InGi light's reaches the SH, as in the untagged pass.
        if (any_light) {
            float3 to_light;
            uint light;
            float3 e = sample_direct_from(origin, nrm, light_u, kDirectOnPath, bake_instance_light_mask(instances[x.instance]),
                                          to_light, light);
            if (point_texel) e /= facing_share(point_samples, x, to_light);
            sh9_basis(to_light, y);
            g_tag_weight = sh9_e_weight(y, x.nrm);
            TAG(1u + 2u * light, e);
            if (((lights[light].bits >> 8) & 0xFFu) == kRouteInGi) {
                add_sh(sh, e, y);
                add_sh(sh_direct, e, y);
                sample_emitted += e;
            }
        }
#else
        if (direct_at_texel) {
            float3 to_light;
            float3 e = sample_direct(origin, nrm, light_u, kDirectAtTexel, bake_instance_light_mask(instances[x.instance]), to_light);
            if (point_texel) e /= facing_share(point_samples, x, to_light);
            // A delta light's radiance projects to its irradiance times Y at its direction.
            sh9_basis(to_light, y);
            add_sh(sh, e, y);
            add_sh(sh_direct, e, y);
            sample_emitted += e;
        }
#endif
        // Uniform over the hemisphere: the fit reads irradiance at normals tilted off x.nrm, so the SH
        // needs the radiance itself, and 2 pi bounds the weight where a cosine pdf would divide by 0.
        // R2 in 32-bit fixed point: a float product keeps only ~6 fraction bits by s = 2^18.
        const uint2 r2 = uint2(3242174889u, 2447445414u) * s + 0x80000000u;
        const float2 u = frac(float2(r2 >> 8) * (1.0f / 16777216.0f) + rot);
        const float3 dir = uniform_hemisphere_dir(nrm, u.x, u.y);
        const float share = 2.0f * kPi / (point_texel ? facing_share(point_samples, x, dir) : 1.0f);
#ifdef BAKE_TAG
        sh9_basis(dir, y);
        g_tag_weight = share * sh9_e_weight(y, x.nrm);
#endif
        bool back_face;
        float3 emitted;
        float3 l = incident_radiance_split(origin, nrm, dir, 1.0f / (2.0f * kPi), tile.bounces, transport.ambient_range, rng,
                                           back_face, emitted);
        emitted *= share;
        float3 bounce = l * share - emitted;
        if (back_face) back_hits += 1.0f;
        if ((transport.flags & kTransportFireflyClamp) != 0u && s >= kFireflyWarmup) {
            const float mean = luminance(float3(sh[0] - sh_direct[0], sh[1] - sh_direct[1], sh[2] - sh_direct[2]))
                               / (kSh9Y0 * float(s));
            const float lum = luminance(bounce);
            if (mean > 0.0f && lum > kFireflyBound * mean) bounce *= kFireflyBound * mean / lum;
        }
        sh9_basis(dir, y);
        add_sh(sh, bounce + emitted, y);
        add_sh(sh_direct, emitted, y);
        sample_emitted += emitted;
        g_skip_owner = owner;
        g_pass_single_sided_backs = added;
        if (emissive_nee_on()) {
            float3 to_emitter;
            uint material;
            float3 e = sample_emissive_from(origin, nrm, kPathHemisphere, rng, to_emitter, material);
            if (point_texel) e /= facing_share(point_samples, x, to_emitter);
            if ((transport.flags & kTransportNeeDropped) == 0u) {
                sh9_basis(to_emitter, y);
#ifdef BAKE_TAG
                g_tag_weight = sh9_e_weight(y, x.nrm);
                TAG(tag_material(material), e);
#endif
                add_sh(sh, e, y);
                add_sh(sh_direct, e, y);
                sample_emitted += e;
            }
        }
        const float v = kSh9Y0 * luminance(sample_emitted);
        dc_lum += v;
        dc_lum_sq += v * v;
    }
    [unroll] for (uint k = 0; k < 27; ++k) accum[idx].sh[k] = sh[k];
#ifndef BAKE_TAG
    [unroll] for (uint k = 0; k < 27; ++k) direct[idx].sh[k] = sh_direct[k];
    direct[idx].back_hits = back_hits;
    direct[idx].dc_lum = dc_lum;
    direct[idx].dc_lum_sq = dc_lum_sq;
#endif
}

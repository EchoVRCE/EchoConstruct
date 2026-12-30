#ifndef ECHO_BAKE_LIGHTS_HLSLI
#define ECHO_BAKE_LIGHTS_HLSLI

// The light tree sampler (BAKE design 4.3.3, BK-LT): bakes::sample_light in
// src/bakes/light_tree.cpp ported op for op, and the punctual law it samples for.
// bake_light_tree_tests runs both sides on the same queries.
// `precise` keeps the compiler from fusing or reordering the arithmetic that picks a branch.

#include "bake_layout.hlsli"

static const uint kBakeLeafFlag = 0x80000000u;
static const uint kBakeNoIndex = 0xFFFFFFFFu;
static const float kBakeMinDistance2 = 1.0e-4f;
static const float kBakeOneMinus = 0.99999994f;
// A median-split tree over 32-bit indices is at most 32 deep; deeper means a corrupt node.
static const uint kBakeMaxTreeDepth = 64u;
static const uint kBakeLightBakedSpot = 1u << 18;   // gpu::kLightBakedSpot

// light: index into the lights buffer, kBakeNoIndex when nothing can light p. position: the light's
// position, or for a directional light the unit vector towards it. pdf: the pick's probability.
struct BakeLightPick { uint light; uint emissive_tri; float3 position; float pdf; };

float bake_saturate_ratio(float x, float width) {
    if (width == 0.0f) return x > 0.0f ? 1.0f : 0.0f;
    return saturate(x / width);
}

// bakes::punctual_factor (src/bakes/bake_lights.cpp), the PC forward shader's per-light law. Not
// clamped: negative between fade_range and range when fade_range < range, as in the game.
float bake_punctual_factor(BakeLight l, float3 surface) {
    uint kind = l.bits & 0xFFu;
    if (kind == 2u) return 1.0f;
    float3 to_light = l.pos - surface;
    float d = sqrt(to_light.x * to_light.x + to_light.y * to_light.y + to_light.z * to_light.z);
    float inverse_power = 1.0f / pow(d, l.atten_exponent);
    float fade_offset = l.atten_exponent == 0.0f ? l.fade_range : 1.0f / pow(l.fade_range, l.atten_exponent);
    if (kind == 0u) {
        if (!(d <= l.range)) return 0.0f;
        float window = bake_saturate_ratio(d / l.range - l.offset_start, l.offset_dist);
        float attenuation = l.atten_exponent == 0.0f ? saturate(1.0f - d / l.fade_range)
                                                     : min(inverse_power - fade_offset, 1.0e4f);
        return window * attenuation;
    }
    float axial = -(to_light.x * l.dir.x + to_light.y * l.dir.y + to_light.z * l.dir.z);
    if (!(axial <= l.range)) return 0.0f;
    float window = bake_saturate_ratio(axial - l.offset_start, l.offset_dist);
    float attenuation = min(inverse_power - fade_offset, 1.0e4f);
    float cos_axis = d > 0.0f ? saturate(axial / d) : 0.0f;
    float cone;
    if ((l.bits & kBakeLightBakedSpot) != 0u) {
        cone = axial > 0.0f && d <= l.range ? l.baked_scale * pow(cos_axis, l.baked_exponent) : 0.0f;
    } else {
        float s = bake_saturate_ratio(cos_axis - l.cos_cone, l.cos_cone_inner - l.cos_cone);
        cone = s * s * s * (s * (6.0f * s - 15.0f) + 10.0f);
    }
    float falloff = cos_axis > 0.0f ? saturate(pow(cos_axis, l.spot_falloff)) : 0.0f;
    return window * attenuation * cone * falloff;
}

// bakes::near_window_distance: how far from a point or spot light, along unit `from_light`, its window
// is still 0. Nothing nearer the light shadows it: the engine's shadow map starts there.
float bake_near_window(BakeLight l, float3 from_light) {
    uint kind = l.bits & 0xFFu;
    if (kind == 0u) return l.offset_start * l.range;
    if (kind != 1u) return 0.0f;
    float cos_axis = dot(from_light, l.dir);
    return cos_axis > 0.0f ? l.offset_start / cos_axis : 0.0f;
}

float bake_light_weight(BakeLight l) {
    precise float w = 0.2126f * abs(l.radiance.x) + 0.7152f * abs(l.radiance.y) + 0.0722f * abs(l.radiance.z);
    return w;
}

float bake_light_importance(BakeLight l, float3 p, float3 n) {
    precise float3 v = l.pos - p;
    precise float d2 = v.x * v.x + v.y * v.y + v.z * v.z;
    if ((l.bits & 0xFFu) == 0u) {
        if (!(d2 <= l.range * l.range)) return 0.0f;
    } else {
        precise float axial = -(v.x * l.dir.x + v.y * l.dir.y + v.z * l.dir.z);
        if (!(axial <= l.range) || !(axial >= l.cos_cone * sqrt(d2))) return 0.0f;
    }
    precise float clamped = max(d2, kBakeMinDistance2);
    precise float receiver = 1.0f;
    if (n.x * n.x + n.y * n.y + n.z * n.z > 0.0f)
        receiver = max(0.0f, n.x * v.x + n.y * v.y + n.z * v.z) / sqrt(clamped);
    precise float importance = bake_light_weight(l) * receiver / clamped;
    return importance;
}

float bake_node_importance(StructuredBuffer<BakeLightNode> nodes, StructuredBuffer<BakeEmitter> emitters,
                           StructuredBuffer<BakeLight> lights, uint index, float3 p, float3 n) {
    BakeLightNode node = nodes[index];
    if (any(p < node.lo) || any(p > node.hi)) return 0.0f;
    if ((node.a & kBakeLeafFlag) != 0u)
        return bake_light_importance(lights[emitters[node.a & ~kBakeLeafFlag].index], p, n);
    precise float3 v = node.centre - p;
    precise float d2 = v.x * v.x + v.y * v.y + v.z * v.z;
    precise float importance = node.power / max(max(d2, node.radius * node.radius), kBakeMinDistance2);
    return importance;
}

float bake_directional_importance(BakeLight l, float3 n) {
    if (!(n.x * n.x + n.y * n.y + n.z * n.z > 0.0f)) return bake_light_weight(l);
    precise float importance = bake_light_weight(l) * max(0.0f, -(n.x * l.dir.x + n.y * l.dir.y + n.z * l.dir.z));
    return importance;
}

// Up to 512 local lights each one can be weighed, so none that matters is drawn with a tiny probability and
// then counted at a huge weight. The tree is faster and only guesses a branch's share.
static const uint kBakeWeighBlock = 32u;   // the draw rescans one block, not every light
static const uint kBakeWeighBlocks = 16u;
static const uint kBakeMaxWeighedLights = kBakeWeighBlock * kBakeWeighBlocks;

// node_count 0: no local emitter. u0 in [0, 1). weigh_each: every light by its own importance where there
// are few enough, else down the tree.
BakeLightPick bake_sample_light(StructuredBuffer<BakeLightNode> nodes, uint node_count,
                                StructuredBuffer<BakeEmitter> emitters, StructuredBuffer<BakeLight> lights,
                                StructuredBuffer<uint> directional, uint directional_count,
                                float3 p, float3 n, float u0, bool weigh_each) {
    BakeLightPick pick;
    pick.light = kBakeNoIndex;
    pick.emissive_tri = kBakeNoIndex;
    pick.position = float3(0.0f, 0.0f, 0.0f);
    pick.pdf = 0.0f;

    precise float directional_total = 0.0f;
    for (uint i = 0; i < directional_count; ++i)
        directional_total += bake_directional_importance(lights[directional[i]], n);
    const uint emitter_count = (node_count + 1u) / 2u;
    const bool weighed = weigh_each && emitter_count <= kBakeMaxWeighedLights;
    precise float block_sum[kBakeWeighBlocks];
    precise float local = 0.0f;
    if (weighed) {
        for (uint b = 0; b * kBakeWeighBlock < emitter_count; ++b) {
            precise float sum = 0.0f;
            const uint end = min((b + 1u) * kBakeWeighBlock, emitter_count);
            for (uint e = b * kBakeWeighBlock; e < end; ++e) sum += bake_light_importance(lights[emitters[e].index], p, n);
            block_sum[b] = sum;
            local += sum;
        }
    } else if (node_count != 0u) {
        local = bake_node_importance(nodes, emitters, lights, 0u, p, n);
    }
    precise float total = directional_total + local;
    if (!(total > 0.0f)) return pick;

    precise float u = min(u0, kBakeOneMinus);
    precise float p_local = local / total;
    // GPU division may round local / local to just under 1, which would send u = kBakeOneMinus to
    // a directional branch with nothing to pick.
    if (u < p_local || !(directional_total > 0.0f)) {
        u = min(u / p_local, kBakeOneMinus);
        if (weighed) {
            precise float local_target = u * local;
            precise float before = 0.0f;
            precise float local_running = 0.0f;
            uint block = 0u;
            for (uint c = 0; c * kBakeWeighBlock < emitter_count; ++c) {
                if (!(block_sum[c] > 0.0f)) continue;
                block = c;
                local_running = before;
                before += block_sum[c];
                if (local_target < before) break;
            }
            const uint last = min((block + 1u) * kBakeWeighBlock, emitter_count);
            for (uint k = block * kBakeWeighBlock; k < last; ++k) {
                const uint light = emitters[k].index;
                precise float w = bake_light_importance(lights[light], p, n);
                if (!(w > 0.0f)) continue;
                pick.light = light;
                pick.pdf = p_local * (w / local);
                local_running += w;
                if (local_target < local_running) break;
            }
            if (pick.light != kBakeNoIndex) pick.position = lights[pick.light].pos;
            return pick;
        }
        precise float pdf = p_local;
        uint index = 0u;
        uint depth = 0u;
        while ((nodes[index].a & kBakeLeafFlag) == 0u) {
            if (++depth > kBakeMaxTreeDepth) return pick;
            uint left = nodes[index].a;
            uint right = nodes[index].b;
            precise float wl = bake_node_importance(nodes, emitters, lights, left, p, n);
            precise float wr = bake_node_importance(nodes, emitters, lights, right, p, n);
            if (!(wl + wr > 0.0f)) return pick;
            precise float p_left = wl / (wl + wr);
            precise float p_right = wr / (wl + wr);
            if (u < p_left) {
                u = min(u / p_left, kBakeOneMinus);
                pdf *= p_left;
                index = left;
            } else {
                u = min((u - p_left) / p_right, kBakeOneMinus);
                pdf *= p_right;
                index = right;
            }
        }
        pick.light = emitters[nodes[index].a & ~kBakeLeafFlag].index;
        pick.position = lights[pick.light].pos;
        pick.pdf = pdf;
        return pick;
    }

    precise float p_directional = directional_total / total;
    u = min((u - p_local) / p_directional, kBakeOneMinus);
    precise float target = u * directional_total;
    precise float running = 0.0f;
    for (uint j = 0; j < directional_count; ++j) {
        precise float w = bake_directional_importance(lights[directional[j]], n);
        if (!(w > 0.0f)) continue;
        pick.light = directional[j];
        pick.pdf = p_directional * (w / directional_total);
        running += w;
        if (target < running) break;
    }
    if (pick.light == kBakeNoIndex) return pick;
    pick.position = -lights[pick.light].dir;
    return pick;
}

#endif

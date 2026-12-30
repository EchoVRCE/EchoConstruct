// BK-LT: the light tree the GI pass draws its one light sample per vertex from (BAKE design 4.3.3).
// src/renderer/shaders/bake_lights.hlsli ports sample_light op for op; keep the two in step.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

#include <echo/bakes/bake.hpp>
#include <echo/foundation/work_counters.hpp>

namespace echo::bakes {
namespace {

constexpr u32 kLeafFlag = 0x80000000u;
constexpr f32 kInf = std::numeric_limits<f32>::infinity();
constexpr f32 kMinDistance2 = 1.0e-4f;   // the engine clamps d^-n at 1e4: 1 cm for n = 2
constexpr f32 kOneMinus = 0x1.fffffep-1f;
constexpr f32 kWorldLimit = 1.0e6f;      // bounds a spot wider than a hemisphere; no level is this large
constexpr f32 kPi = 3.14159265358979f;

Vec3 sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
f32 dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
f32 axis_of(Vec3 v, int k) { return k == 0 ? v.x : k == 1 ? v.y : v.z; }

struct Box {
    Vec3 lo{kInf, kInf, kInf}, hi{-kInf, -kInf, -kInf};
    void grow(const Box& b) {
        lo = {std::min(lo.x, b.lo.x), std::min(lo.y, b.lo.y), std::min(lo.z, b.lo.z)};
        hi = {std::max(hi.x, b.hi.x), std::max(hi.y, b.hi.y), std::max(hi.z, b.hi.z)};
    }
    bool empty() const { return !(lo.x <= hi.x && lo.y <= hi.y && lo.z <= hi.z); }
    Vec3 centre() const { return {0.5f * (lo.x + hi.x), 0.5f * (lo.y + hi.y), 0.5f * (lo.z + hi.z)}; }
};

Box cube(Vec3 c, f32 r) { return {{c.x - r, c.y - r, c.z - r}, {c.x + r, c.y + r, c.z + r}}; }

f32 weight_of(const gpu::Light& l) {
    return 0.2126f * std::fabs(l.radiance[0]) + 0.7152f * std::fabs(l.radiance[1])
         + 0.0722f * std::fabs(l.radiance[2]);
}

// Every point where punctual_factor can be nonzero: the engine's range test (radial for a point, axial
// for a spot) and a spot's outer cone; a baked spot's hemisphere is cut at range like a point's. Not cut at fade_range: the shader's light goes negative past
// it, and the tree must be able to pick it there too.
Box reach_box(const BakeLight& l) {
    if (!(l.range > 0.f)) return Box{};
    if (l.kind == LightKind::Point || baked_spot(l)) return cube(l.position, l.range);
    const f32 c = spot_support_cos(l);
    if (!(c > 0.f)) return cube(l.position, kWorldLimit);
    // The cone cut at axial distance `range` is the hull of its apex and the cap disc.
    const f32 cap_radius = l.range * std::sqrt(std::max(0.f, 1.f - c * c)) / c;
    const Vec3 d = l.direction;
    const Vec3 cap{l.position.x + d.x * l.range, l.position.y + d.y * l.range, l.position.z + d.z * l.range};
    const Vec3 half{cap_radius * std::sqrt(std::max(0.f, 1.f - d.x * d.x)),
                    cap_radius * std::sqrt(std::max(0.f, 1.f - d.y * d.y)),
                    cap_radius * std::sqrt(std::max(0.f, 1.f - d.z * d.z))};
    Box hull{l.position, l.position};
    hull.grow({sub(cap, half), {cap.x + half.x, cap.y + half.y, cap.z + half.z}});
    return hull;
}

bool in_transport(const BakeLight& l, const gpu::Light& g) {
    if (l.rule.route == LightRoute::Ignored) return false;
    if (l.rule.route != LightRoute::InGi && !l.rule.bounce_in_gi) return false;
    // The diffuse flag gates the forward shader only. A light the runtime does not add is lit by the bake alone,
    // with or without it (stock war_room's and fission's flagless baked points light their rooms).
    if ((l.flags & kDiffuseLightFlag) == 0 && (l.usage & kLightUsageRuntime) != 0) return false;
    return weight_of(g) > 0.f;
}

gpu::Light gpu_light(const BakeLight& l) {
    gpu::Light g{};
    g.pos[0] = l.position.x; g.pos[1] = l.position.y; g.pos[2] = l.position.z;
    g.range = l.range;
    g.dir[0] = l.direction.x; g.dir[1] = l.direction.y; g.dir[2] = l.direction.z;
    g.cos_cone = l.kind == LightKind::Spot ? spot_support_cos(l) : -1.f;
    g.radiance[0] = l.colour.r * l.intensity;
    g.radiance[1] = l.colour.g * l.intensity;
    g.radiance[2] = l.colour.b * l.intensity;
    g.bits = static_cast<u32>(l.kind) | static_cast<u32>(l.rule.route) << 8 | (l.rule.bounce_in_gi ? 1u : 0u) << 16
             | (punocc_channel(l) ? gpu::kLightPunOccChannel : 0u) | (baked_spot(l) ? gpu::kLightBakedSpot : 0u);
    if (baked_spot(l)) {
        g.baked_scale = baked_spot_scale(l);
        g.baked_exponent = baked_spot_exponent();
    }
    g.fade_range = l.fade_range;
    g.light_mask = l.light_mask;
    g.atten_exponent = l.atten_exponent;
    g.cos_cone_inner = l.cone_cos_inner;
    g.spot_falloff = l.spot_falloff;
    g.offset_start = l.offset_start;
    g.offset_dist = l.offset_dist;
    g.flags = l.flags;
    std::fill(std::begin(g.fixtures), std::end(g.fixtures), kNoIndex);
    return g;
}

struct Item {
    u32 emitter{};
    Vec3 position{};
    Box box;
    Vec3 centre{};
    f32 weight{};
    Vec3 axis{};
    f32 theta_o{}, theta_e{};
};

struct Builder {
    LightTree& tree;
    std::vector<Item>& items;
    u32 depth{};

    u32 build(u32 first, u32 last, u32 level) {
        depth = std::max(depth, level);
        const u32 index = static_cast<u32>(tree.nodes.size());
        tree.nodes.emplace_back();
        Box box, centres, positions;
        f32 power = 0.f;
        Vec3 axis_sum{};
        for (u32 i = first; i < last; ++i) {
            const Item& it = items[i];
            box.grow(it.box);
            centres.grow({it.centre, it.centre});
            positions.grow({it.position, it.position});
            power += it.weight;
            axis_sum = {axis_sum.x + it.axis.x, axis_sum.y + it.axis.y, axis_sum.z + it.axis.z};
        }
        // A bounding orientation cone: about the mean axis, wide enough for every member's cone.
        f32 theta_o = kPi, theta_e = 0.f;
        Vec3 axis{0.f, 0.f, 1.f};
        const f32 len = std::sqrt(dot(axis_sum, axis_sum));
        if (len > 1.0e-6f) {
            axis = {axis_sum.x / len, axis_sum.y / len, axis_sum.z / len};
            theta_o = 0.f;
            for (u32 i = first; i < last; ++i) {
                const f32 between = std::acos(std::clamp(dot(axis, items[i].axis), -1.f, 1.f));
                theta_o = std::max(theta_o, std::min(kPi, between + items[i].theta_o));
            }
        }
        for (u32 i = first; i < last; ++i) theta_e = std::max(theta_e, items[i].theta_e);

        gpu::LightNode node{};
        node.lo[0] = box.lo.x; node.lo[1] = box.lo.y; node.lo[2] = box.lo.z;
        node.hi[0] = box.hi.x; node.hi[1] = box.hi.y; node.hi[2] = box.hi.z;
        const Vec3 centre = positions.centre();
        f32 radius2 = 0.f;
        for (u32 i = first; i < last; ++i) {
            const Vec3 v = sub(items[i].position, centre);
            radius2 = std::max(radius2, dot(v, v));
        }
        node.centre[0] = centre.x; node.centre[1] = centre.y; node.centre[2] = centre.z;
        node.radius = std::sqrt(radius2);
        node.power = power;
        node.axis[0] = axis.x; node.axis[1] = axis.y; node.axis[2] = axis.z;
        node.cos_theta_o = std::cos(theta_o);
        node.cos_theta_e = std::cos(theta_e);
        if (last - first == 1) {
            node.a = items[first].emitter | kLeafFlag;
            node.b = 1;
            tree.nodes[index] = node;
            return index;
        }
        const Vec3 extent = sub(centres.hi, centres.lo);
        const int split = extent.x >= extent.y && extent.x >= extent.z ? 0 : extent.y >= extent.z ? 1 : 2;
        std::sort(items.begin() + first, items.begin() + last, [split](const Item& l, const Item& r) {
            const f32 a = axis_of(l.centre, split), b = axis_of(r.centre, split);
            return a != b ? a < b : l.emitter < r.emitter;
        });
        const u32 mid = first + (last - first) / 2;
        node.a = build(first, mid, level + 1);
        node.b = build(mid, last, level + 1);
        tree.nodes[index] = node;
        return index;
    }
};

f32 light_importance(const gpu::Light& l, Vec3 p, Vec3 n) {
    const Vec3 v{l.pos[0] - p.x, l.pos[1] - p.y, l.pos[2] - p.z};
    const f32 d2 = dot(v, v);
    if ((l.bits & 0xFFu) == static_cast<u32>(LightKind::Point)) {
        if (!(d2 <= l.range * l.range)) return 0.f;
    } else {
        const f32 axial = -(v.x * l.dir[0] + v.y * l.dir[1] + v.z * l.dir[2]);
        if (!(axial <= l.range) || !(axial >= l.cos_cone * std::sqrt(d2))) return 0.f;
    }
    const f32 clamped = std::max(d2, kMinDistance2);
    f32 receiver = 1.f;
    if (dot(n, n) > 0.f) receiver = std::max(0.f, dot(n, v)) / std::sqrt(clamped);
    return weight_of(l) * receiver / clamped;
}

f32 node_importance(const LightTree& t, u32 index, Vec3 p, Vec3 n) {
    const gpu::LightNode& node = t.nodes[index];
    if (p.x < node.lo[0] || p.y < node.lo[1] || p.z < node.lo[2]
        || p.x > node.hi[0] || p.y > node.hi[1] || p.z > node.hi[2]) return 0.f;
    if ((node.a & kLeafFlag) != 0) return light_importance(t.lights[t.emitters[node.a & ~kLeafFlag].index], p, n);
    const Vec3 v{node.centre[0] - p.x, node.centre[1] - p.y, node.centre[2] - p.z};
    const f32 d2 = dot(v, v);
    return node.power / std::max(std::max(d2, node.radius * node.radius), kMinDistance2);
}

f32 directional_importance(const gpu::Light& l, Vec3 n) {
    if (!(dot(n, n) > 0.f)) return weight_of(l);
    return weight_of(l) * std::max(0.f, -(n.x * l.dir[0] + n.y * l.dir[1] + n.z * l.dir[2]));
}

}  // namespace

u32 traced_light_masks(const BakeInputs& in) {
    if (in.instances.empty()) return 0xFFFF;
    u32 masks = 0;
    for (const BakeInstance& inst : in.instances) {
        if (inst.ref_count != 0) masks |= inst.light_mask;
    }
    return masks;
}

namespace {

gpu::LightRegion unit_map(const Obb& box) {
    const Quat& q = box.rot;
    // Rows of R^T, R the rotation box.rot applies to local vectors (probe_set's rotate).
    const f32 rt[3][3] = {{1 - 2 * (q.y * q.y + q.z * q.z), 2 * (q.x * q.y + q.z * q.w), 2 * (q.x * q.z - q.y * q.w)},
                          {2 * (q.x * q.y - q.z * q.w), 1 - 2 * (q.x * q.x + q.z * q.z), 2 * (q.y * q.z + q.x * q.w)},
                          {2 * (q.x * q.z + q.y * q.w), 2 * (q.y * q.z - q.x * q.w), 1 - 2 * (q.x * q.x + q.y * q.y)}};
    const f32 half[3] = {std::fabs(box.half.x), std::fabs(box.half.y), std::fabs(box.half.z)};
    const f32 pos[3] = {box.pos.x, box.pos.y, box.pos.z};
    gpu::LightRegion r{};
    for (int i = 0; i < 3; ++i) {
        f32 offset = 0.f;
        for (int j = 0; j < 3; ++j) {
            r.to_unit[i * 4 + j] = rt[i][j] / half[i];
            offset += rt[i][j] * pos[j];
        }
        r.to_unit[i * 4 + 3] = -offset / half[i];
    }
    return r;
}

// The boxes of the type-2 irradiance volumes that name light `index` of in.lights; their primary light
// (SubmitLightVolumes) is the one the engine hands what those boxes hold.
std::vector<gpu::LightRegion> named_volume_boxes(const BakeInputs& in, u32 index) {
    std::vector<gpu::LightRegion> boxes;
    for (const VolumeSpec& v : in.volumes) {
        if (v.primary_light_type != 2 || nth_directional(in.lights, v.light_ref) != index) continue;
        if (v.box.half.x == 0.f || v.box.half.y == 0.f || v.box.half.z == 0.f) continue;
        boxes.push_back(unit_map(v.box));
    }
    return boxes;
}

}  // namespace

// A baked light keeps its PunOcc channel: the stock PunOcc map still picks it under StrongestPunctual.
bool punocc_channel(const BakeLight& l) noexcept {
    return l.rule.route == LightRoute::RuntimePunOcc || ((l.flags & kPunOccLightFlag) != 0 && (l.usage & kLightUsageRuntime) == 0);
}

f32 punocc_contribution(const BakeLight& l, Vec3 p, Vec3 n) noexcept {
    const Vec3 v{l.position.x - p.x, l.position.y - p.y, l.position.z - p.z};
    const f32 d2 = v.x * v.x + v.y * v.y + v.z * v.z;
    if (d2 <= kMinDistance2) return 0.f;
    const f32 n_dot_l = (n.x * v.x + n.y * v.y + n.z * v.z) / std::sqrt(d2);
    if (n_dot_l <= 0.f) return 0.f;
    const f32 weight = 0.2126f * std::abs(l.colour.r * l.intensity) + 0.7152f * std::abs(l.colour.g * l.intensity)
                       + 0.0722f * std::abs(l.colour.b * l.intensity);
    // punocc_overlap_tests' must-fail: the light chosen by its raw intensity.
    if (perf::mutant("punocc-raw-intensity")) return weight;
    return std::max(0.f, punctual_factor(l, p)) * weight * n_dot_l;
}

void count_punocc_overlaps(std::span<const BakeLight> lights, std::span<const gpu::Texel> texels,
                           std::vector<PunOccOverlap>& counts) {
    std::vector<u32> shadowed;
    for (u32 i = 0; i < lights.size(); ++i)
        if (punocc_channel(lights[i]) && lights[i].kind != LightKind::Directional) shadowed.push_back(i);
    if (shadowed.size() < 2) return;
    for (const gpu::Texel& t : texels) {
        if (t.instance == kNoIndex) continue;
        const Vec3 p{t.pos[0], t.pos[1], t.pos[2]}, n{t.nrm[0], t.nrm[1], t.nrm[2]};
        f32 best = 0.f, second = 0.f;
        u32 best_light = 0, second_light = 0;
        for (const u32 i : shadowed) {
            const BakeLight& l = lights[i];
            const f32 dx = l.position.x - p.x, dy = l.position.y - p.y, dz = l.position.z - p.z;
            if (dx * dx + dy * dy + dz * dz > l.range * l.range) continue;   // both laws are 0 past range
            const f32 c = punocc_contribution(l, p, n);
            if (c > best) {
                second = best, second_light = best_light;
                best = c, best_light = i;
            } else if (c > second) {
                second = c, second_light = i;
            }
        }
        if (second <= 0.f || second < kPunOccOverlapShare * best) continue;
        const u32 a = std::min(best_light, second_light), b = std::max(best_light, second_light);
        const auto pair = std::find_if(counts.begin(), counts.end(), [&](const PunOccOverlap& o) { return o.light_a == a && o.light_b == b; });
        if (pair != counts.end()) ++pair->texels;
        else counts.push_back({a, b, 1});
    }
}

std::vector<Diagnostic> punocc_overlap_warnings(std::span<const BakeLight> lights, std::span<const PunOccOverlap> counts) {
    std::vector<PunOccOverlap> big;
    for (const PunOccOverlap& o : counts)
        if (o.texels >= kPunOccOverlapWarnTexels) big.push_back(o);
    std::sort(big.begin(), big.end(), [](const PunOccOverlap& a, const PunOccOverlap& b) { return a.texels > b.texels; });
    const auto name = [&](u32 i) {
        const BakeLight& l = lights[i];
        char text[96];
        std::snprintf(text, sizeof text, "%s light %u at (%.1f, %.1f, %.1f)", l.kind == LightKind::Spot ? "spot" : "point",
                      l.row, l.position.x, l.position.y, l.position.z);
        return std::string(text);
    };
    std::vector<Diagnostic> out;
    for (const PunOccOverlap& o : big) {
        out.push_back({Severity::Warning, "BAKE.PUNOCC.OVERLAP",
                       "Two shadowed lights light the same surfaces (" + std::to_string(o.texels) + " texels): " + name(o.light_a)
                           + " and " + name(o.light_b) + ". The baked shadow keeps only the stronger one's at each texel, so "
                           "there the other is shadowed as if it stood where the stronger one does.",
                       "LightAssignment", std::nullopt});
    }
    return out;
}

LightTree build_light_tree(const BakeInputs& in) {
    LightTree tree;
    std::vector<Item> items;
    const u32 receivers = traced_light_masks(in);
    for (u32 row = 0; row < in.lights.size(); ++row) {
        const BakeLight& l = in.lights[row];
        if (l.rule.route == LightRoute::Ignored) continue;
        const u32 index = static_cast<u32>(tree.lights.size());
        tree.lights.push_back(gpu_light(l));
        if (!light_reaches(l.light_mask, receivers)) {
            // A light no traced surface takes is a volume's light or nothing. Stock holds only its bounce
            // (LIGHTMASK_BAKE 5): its direct term is the engine's to add, inside the volume, at runtime.
            std::vector<gpu::LightRegion> boxes = named_volume_boxes(in, row);
            if (boxes.empty()) continue;
            BakeLight bounced = l;
            bounced.rule = {l.rule.route == LightRoute::InGi ? LightRoute::RuntimeOnly : l.rule.route, true};
            gpu::Light& g = tree.lights.back();
            g = gpu_light(bounced);
            g.region_first = static_cast<u32>(tree.regions.size());
            g.region_count = static_cast<u32>(boxes.size());
            tree.regions.insert(tree.regions.end(), boxes.begin(), boxes.end());
            if (!in_transport(bounced, g)) continue;
        } else if (!in_transport(l, tree.lights.back())) {
            continue;
        }
        if (l.kind == LightKind::Directional) {
            tree.directional.push_back(index);
            continue;
        }
        Item it;
        it.box = reach_box(l);
        if (it.box.empty()) continue;
        it.emitter = static_cast<u32>(tree.emitters.size());
        it.position = l.position;
        it.centre = it.box.centre();
        it.weight = weight_of(tree.lights.back());
        if (l.kind == LightKind::Spot) {
            it.axis = l.direction;
            it.theta_e = std::acos(std::clamp(spot_support_cos(l), -1.f, 1.f));
        } else {
            it.theta_o = kPi;
            it.theta_e = 0.5f * kPi;
        }
        tree.emitters.push_back({0u, index, 0u, 0u});
        items.push_back(it);
    }
    if (!items.empty()) Builder{tree, items}.build(0, static_cast<u32>(items.size()), 0);
    return tree;
}

// Up to this many local lights each one is weighed; the tree, which only guesses a branch's share, is for more.
constexpr size_t kWeighBlock = 32;   // the draw rescans one block, not every light
constexpr size_t kWeighBlocks = 16;
constexpr size_t kMaxWeighedLights = kWeighBlock * kWeighBlocks;

LightPick sample_light(const LightTree& t, const BakeInputs&, Vec3 p, Vec3 n, f32 u0, f32, f32) {
    LightPick pick;
    f32 directional_total = 0.f;
    for (const u32 i : t.directional) directional_total += directional_importance(t.lights[i], n);
    const std::span<const gpu::Emitter> emitters = t.emitters;
    const auto block_of = [&](size_t b) { return emitters.subspan(b * kWeighBlock, std::min(kWeighBlock, emitters.size() - b * kWeighBlock)); };
    const bool weighed = emitters.size() <= kMaxWeighedLights;
    f32 block_sum[kWeighBlocks];
    f32 local = 0.f;
    if (weighed) {
        for (size_t b = 0; b * kWeighBlock < emitters.size(); ++b) {
            f32 sum = 0.f;
            for (const gpu::Emitter& e : block_of(b)) sum += light_importance(t.lights[e.index], p, n);
            block_sum[b] = sum;
            local += sum;
        }
    } else {
        local = node_importance(t, 0, p, n);
    }
    const f32 total = directional_total + local;
    if (!(total > 0.f)) return pick;

    f32 u = std::min(u0, kOneMinus);
    const f32 p_local = local / total;
    // Mirrors the GPU, whose division may round local / local to just under 1.
    if (u < p_local || !(directional_total > 0.f)) {
        u = std::min(u / p_local, kOneMinus);
        if (weighed) {
            const f32 target = u * local;
            f32 before = 0.f, running = 0.f;
            size_t block = 0;
            for (size_t b = 0; b * kWeighBlock < emitters.size(); ++b) {
                if (!(block_sum[b] > 0.f)) continue;
                block = b;
                running = before;
                before += block_sum[b];
                if (target < before) break;
            }
            for (const gpu::Emitter& e : block_of(block)) {
                const gpu::Light& l = t.lights[e.index];
                const f32 w = light_importance(l, p, n);
                if (!(w > 0.f)) continue;
                pick.light = e.index;
                pick.point = {l.pos[0], l.pos[1], l.pos[2]};
                pick.pdf = p_local * (w / local);
                running += w;
                if (target < running) break;
            }
            return pick;
        }
        f32 pdf = p_local;
        u32 index = 0;
        while ((t.nodes[index].a & kLeafFlag) == 0) {
            const u32 left = t.nodes[index].a, right = t.nodes[index].b;
            const f32 wl = node_importance(t, left, p, n);
            const f32 wr = node_importance(t, right, p, n);
            if (!(wl + wr > 0.f)) return pick;
            // Each branch divides its own weight: 1 - p_left loses the digits the pdf needs.
            const f32 p_left = wl / (wl + wr), p_right = wr / (wl + wr);
            if (u < p_left) {
                u = std::min(u / p_left, kOneMinus);
                pdf *= p_left;
                index = left;
            } else {
                u = std::min((u - p_left) / p_right, kOneMinus);
                pdf *= p_right;
                index = right;
            }
        }
        pick.light = t.emitters[t.nodes[index].a & ~kLeafFlag].index;
        const gpu::Light& l = t.lights[pick.light];
        pick.point = {l.pos[0], l.pos[1], l.pos[2]};
        pick.pdf = pdf;
        return pick;
    }

    // A directional light has no position: `point` is the unit vector towards it.
    const f32 p_directional = directional_total / total;
    u = std::min((u - p_local) / p_directional, kOneMinus);
    const f32 target = u * directional_total;
    f32 running = 0.f;
    for (const u32 i : t.directional) {
        const f32 w = directional_importance(t.lights[i], n);
        if (!(w > 0.f)) continue;
        pick.light = i;
        pick.pdf = p_directional * (w / directional_total);
        running += w;
        if (target < running) break;
    }
    if (pick.light == kNoIndex) return pick;
    const gpu::Light& l = t.lights[pick.light];
    pick.point = {-l.dir[0], -l.dir[1], -l.dir[2]};
    return pick;
}

}  // namespace echo::bakes

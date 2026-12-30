#include "vertex_snap.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <random>

#include <ui/handle_math.hpp>

#include "add_catalog.hpp"

namespace echo::shell {
namespace {

constexpr f32 kPi = 3.14159265358979f;
constexpr f32 kSmallestSize = 0.01f;
constexpr f32 kFinestTurnStep = 0.1f;   // degrees; a finer step is any angle in all but name

bool g_snap_includes_hidden = false;
bool g_vary_unseeded = false;

Vec3 sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
f32  dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
f32  distance_sq(Vec3 a, Vec3 b) { return dot(sub(a, b), sub(a, b)); }

template <std::size_t N>
Vec3 nearest_of(const std::array<Vec3, N>& points, Vec3 to) {
    return *std::min_element(points.begin(), points.end(),
                             [&](Vec3 a, Vec3 b) { return distance_sq(a, to) < distance_sq(b, to); });
}

// The turn taking world up onto the unit `up`.
Quat tilt_onto(Vec3 up) {
    const Vec3 axis = cross(Vec3{0.f, 1.f, 0.f}, up);
    const f32  sine = std::sqrt(dot(axis, axis));
    if (sine < 1e-6f) return up.y >= 0.f ? Quat{} : ui::inspect::quat_axis_angle(Vec3{1.f, 0.f, 0.f}, kPi);
    return ui::inspect::quat_axis_angle(Vec3{axis.x / sine, axis.y / sine, axis.z / sine}, std::atan2(sine, up.y));
}

}  // namespace

std::optional<Vec3> nearest_vertex(const std::array<Vec3, 3>& tri, Vec3 point) {
    const Vec3 e0 = sub(tri[1], tri[0]);
    const Vec3 e1 = sub(tri[2], tri[0]);
    const Vec3 normal = cross(e0, e1);
    // Squared sine of the corner angle: a sliver or a collapsed edge has no corner worth snapping to.
    if (!(dot(normal, normal) > 1e-10f * dot(e0, e0) * dot(e1, e1))) return std::nullopt;
    return nearest_of(tri, point);
}

std::optional<VertexSnapTarget> vertex_snap_target(const render::LiveScene& live, const render::Ray& ray, render::PickFilter view,
                                                   std::span<const ActorId> dragged) {
    view.user_hidden = g_snap_includes_hidden;
    view.user_locked = false;
    view.skip = dragged;
    const std::optional<render::PickHit> hit = live.pick(ray, nullptr, view);
    if (!hit) return std::nullopt;
    if (hit->tri) {
        if (const std::optional<Vec3> corner = nearest_vertex(*hit->tri, hit->point)) return VertexSnapTarget{*corner, SnapSource::Vertex, hit->actor};
        return VertexSnapTarget{hit->point, SnapSource::HitPoint, hit->actor};
    }
    return VertexSnapTarget{nearest_of(live.placement_corners(hit->placement), hit->point), SnapSource::Corner, hit->actor};
}

VaryRng::VaryRng(u64 seed) noexcept : seed_(seed), state_(seed) {
    if (g_vary_unseeded) state_ = (static_cast<u64>(std::random_device{}()) << 32) ^ std::random_device{}();
}

u64 VaryRng::next() noexcept {
    u64 z = (state_ += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

f32 VaryRng::unit() noexcept { return static_cast<f32>(next() >> 40) * (1.f / 16777216.f); }

bool vary_applies(AddItem item) { return item == AddItem::Props || item == AddItem::Kits || item == AddItem::Effects; }

PlacementVariation vary_placement(const PlacementVary& vary, VaryRng& rng, const AddPlace& place, AddItem item) {
    PlacementVariation out;
    if (!vary_applies(item)) return out;
    if (vary.random_turn) {
        if (vary.turn_step_deg > 0.f) {
            const f32 step = std::max(vary.turn_step_deg, kFinestTurnStep);
            const u64 steps = std::max<u64>(1, static_cast<u64>(std::floor(360.f / step + 1e-4f)));
            out.yaw_deg = step * static_cast<f32>(rng.next() % steps);
        } else {
            out.yaw_deg = rng.unit() * 360.f;
        }
    }
    if (vary.random_size && std::isfinite(vary.size_min) && std::isfinite(vary.size_max)) {
        const f32 lo = std::max(std::min(vary.size_min, vary.size_max), kSmallestSize);
        const f32 hi = std::max(std::max(vary.size_min, vary.size_max), lo);
        out.scale = lo + rng.unit() * (hi - lo);
    }
    if (vary.align_to_surface && place.normal) {
        const Vec3 n = *place.normal;
        const f32  length = std::sqrt(dot(n, n));
        if (length > 1e-4f) out.up = Vec3{n.x / length, n.y / length, n.z / length};
    }
    return out;
}

Trs apply_variation(Trs pose, const PlacementVariation& v) {
    Quat turn = ui::inspect::quat_axis_angle(Vec3{0.f, 1.f, 0.f}, v.yaw_deg * kPi / 180.f);
    if (v.up) turn = ui::inspect::quat_mul(tilt_onto(*v.up), turn);
    pose.rot = ui::inspect::quat_mul(turn, pose.rot);
    pose.scale = Vec3{pose.scale.x * v.scale, pose.scale.y * v.scale, pose.scale.z * v.scale};
    return pose;
}

std::string variation_info(const PlacementVariation& v, u64 seed) {
    std::string out;
    char        part[64];
    const auto  add = [&](const char* text) {
        if (!out.empty()) out += ", ";
        out += text;
    };
    if (v.yaw_deg != 0.f) {
        std::snprintf(part, sizeof part, "turned %.0f\xc2\xb0", v.yaw_deg);
        add(part);
    }
    if (v.scale != 1.f) {
        std::snprintf(part, sizeof part, "size %.2f", v.scale);
        add(part);
    }
    if (v.up) add("aligned to the surface");
    if (out.empty()) return out;
    out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    if (v.yaw_deg != 0.f || v.scale != 1.f) {
        std::snprintf(part, sizeof part, " (random seed %llu)", static_cast<unsigned long long>(seed));
        out += part;
    }
    return out;
}

void set_snap_mutant(std::string_view name) { g_snap_includes_hidden = name == "include-hidden"; }
void set_vary_mutant(std::string_view name) { g_vary_unseeded = name == "unseeded"; }

}  // namespace echo::shell

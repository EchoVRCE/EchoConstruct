#include "agent/collision_index.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <future>

#include <echo/renderer/face_pick.hpp>
#include <ui/app_jobs.hpp>
#include <ui/collision_overlay.hpp>
#include <ui/controller.hpp>

#include "agent/spatial_math.hpp"

namespace echo::agent {
namespace {

bool has_area(const codecs::Triangle& t) { return length(cross(t[1] - t[0], t[2] - t[0])) > 1e-6f; }

// Ericson, Real-Time Collision Detection 5.1.5.
Vec3 closest_on_triangle(Vec3 p, const codecs::Triangle& t) {
    const Vec3 a = t[0], b = t[1], c = t[2];
    const Vec3 ab = b - a, ac = c - a, ap = p - a;
    const f32  d1 = dot(ab, ap), d2 = dot(ac, ap);
    if (d1 <= 0.f && d2 <= 0.f) return a;
    const Vec3 bp = p - b;
    const f32  d3 = dot(ab, bp), d4 = dot(ac, bp);
    if (d3 >= 0.f && d4 <= d3) return b;
    const f32 vc = d1 * d4 - d3 * d2;
    if (vc <= 0.f && d1 >= 0.f && d3 <= 0.f) return a + ab * (d1 / (d1 - d3));
    const Vec3 cp = p - c;
    const f32  d5 = dot(ab, cp), d6 = dot(ac, cp);
    if (d6 >= 0.f && d5 <= d6) return c;
    const f32 vb = d5 * d2 - d1 * d6;
    if (vb <= 0.f && d2 >= 0.f && d6 <= 0.f) return a + ac * (d2 / (d2 - d6));
    const f32 va = d3 * d6 - d5 * d4;
    if (va <= 0.f && d4 - d3 >= 0.f && d5 - d6 >= 0.f) return b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));
    const f32 denom = 1.f / (va + vb + vc);
    return a + ab * (vb * denom) + ac * (vc * denom);
}

// Separating axes (Akenine-Moller): the box's three, the triangle's normal and the nine edge crosses.
bool crosses_box(const codecs::Triangle& t, Vec3 centre, Vec3 half) {
    const Vec3 v[3] = {t[0] - centre, t[1] - centre, t[2] - centre};
    const Vec3 edges[3] = {v[1] - v[0], v[2] - v[1], v[0] - v[2]};
    const auto separated = [&](Vec3 axis) {
        const f32 p0 = dot(v[0], axis), p1 = dot(v[1], axis), p2 = dot(v[2], axis);
        const f32 r = half.x * std::fabs(axis.x) + half.y * std::fabs(axis.y) + half.z * std::fabs(axis.z);
        return (std::min)({p0, p1, p2}) > r || (std::max)({p0, p1, p2}) < -r;
    };
    const Vec3 units[3] = {{1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}, {0.f, 0.f, 1.f}};
    for (const Vec3& u : units)
        if (separated(u)) return false;
    if (separated(cross(edges[0], edges[1]))) return false;
    for (const Vec3& u : units)
        for (const Vec3& e : edges)
            if (separated(cross(u, e))) return false;
    return true;
}

}  // namespace

CollisionIndex::CollisionIndex(std::vector<codecs::Triangle> triangles, std::string basis)
    : triangles_(std::move(triangles)), basis_(std::move(basis)) {
    std::erase_if(triangles_, [](const codecs::Triangle& t) { return !has_area(t); });
    std::vector<Vec3> lo(triangles_.size()), hi(triangles_.size()), centre(triangles_.size());
    for (std::size_t i = 0; i < triangles_.size(); ++i) render::triangle_box(triangles_[i][0], triangles_[i][1], triangles_[i][2], lo[i], hi[i], centre[i]);
    bvh_.build(lo, hi, centre);
}

std::optional<RayHit> CollisionIndex::raycast(Vec3 origin, Vec3 dir, f32 max) const {
    const Vec3 d = normalized(dir);
    f32        best = max;
    u32        best_index = 0;
    bool       found = false;
    bvh_.walk(origin, d, best, [&](u32 i) {
        const codecs::Triangle& t = triangles_[i];
        f32 along = 0.f;
        if (render::ray_triangle(origin, d, t[0], t[1], t[2], along) && along <= best && (!found || along < best || i < best_index)) {
            best = along;
            best_index = i;
            found = true;
        }
    });
    if (!found) return std::nullopt;
    const codecs::Triangle& t = triangles_[best_index];
    Vec3 normal = normalized(cross(t[1] - t[0], t[2] - t[0]));
    if (dot(normal, d) > 0.f) normal = normal * -1.f;
    return RayHit{std::nullopt, best, origin + d * best, normal};
}

u32 CollisionIndex::touching(const Aabb& box) const {
    const Vec3 centre = (box.lo + box.hi) * 0.5f, half = (box.hi - box.lo) * 0.5f;
    u32        count = 0;
    bvh_.walk_box(box.lo, box.hi, [&](u32 i) { count += crosses_box(triangles_[i], centre, half) ? 1 : 0; });
    return count;
}

u32 CollisionIndex::touching_sphere(Vec3 centre, f32 radius) const {
    const Vec3 r{radius, radius, radius};
    u32        count = 0;
    bvh_.walk_box(centre - r, centre + r, [&](u32 i) {
        const Vec3 gap = closest_on_triangle(centre, triangles_[i]) - centre;
        count += dot(gap, gap) <= radius * radius ? 1 : 0;
    });
    return count;
}

std::optional<std::pair<Vec3, f32>> CollisionIndex::nearest(Vec3 point, f32 max) const {
    // Grow the search box until it holds a point no farther than its own half-width: nothing outside can be nearer.
    for (f32 reach = (std::min)(1.f, max);; reach = (std::min)(reach * 4.f, max)) {
        std::optional<std::pair<Vec3, f32>> best;
        const Vec3                          r{reach, reach, reach};
        bvh_.walk_box(point - r, point + r, [&](u32 i) {
            const Vec3 on = closest_on_triangle(point, triangles_[i]);
            const f32  d = length(on - point);
            if (d <= reach && (!best || d < best->second)) best = std::pair{on, d};
        });
        if (best || reach >= max) return best;
    }
}

namespace {

struct Landed {
    std::shared_ptr<const ui::EditorController::CollisionDecode> decode;
    std::shared_ptr<const CollisionIndex>                        index;
};

struct IndexKey {
    u64         generation{};
    u64         revision{};
    const void* source{};
    u64         edits{};
    friend bool operator==(const IndexKey&, const IndexKey&) = default;
};

struct IndexState {
    bool                                  built{};
    IndexKey                              built_key;
    std::shared_ptr<const CollisionIndex> index;
    IndexKey                              job_key;
    std::future<Landed>                   job;
    ui::EditorController::DocumentSnapshot snapshot;
};

}  // namespace

CollisionLookup current_collision_index(ui::EditorController& c) {
    static IndexState s;
    const IndexKey    key{c.document_generation(), c.collision_revision(), c.collision_source(), c.edit_revision()};
    if (s.job.valid() && s.job.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        Landed landed = s.job.get();
        c.adopt_collision_decode(s.job_key.source, std::move(landed.decode));   // ignored unless still current
        s.built = true;
        s.built_key = s.job_key;
        s.index = std::move(landed.index);
    }
    if (s.built && s.built_key == key) return {s.index, false};
    if (s.job.valid()) return {nullptr, true};
    std::optional<ui::EditorController::ShippedCollisionInput> input = c.shipped_collision_input(s.snapshot);
    if (!input || !ui::EditorController::collision_bodies_in(*input->document)) {
        s.built = true;
        s.built_key = key;
        s.index = nullptr;
        return {nullptr, false};
    }
    s.job_key = key;
    // The collision view asks for the same state's shipped collision at once: both wait on one computation.
    std::shared_future<std::shared_ptr<const ShippedCollision>> shipped = ui::shared_shipped_collision(c, [&] { return input; });
    s.job = ui::app_async([input = std::move(input), shipped = std::move(shipped),
                                            decode = c.cached_collision_decode()]() mutable {
        const std::optional<ui::EditorController::ShippedCollisionInput> copy = std::move(input);   // freed on return
        Landed                                  landed;
        const std::shared_ptr<const ShippedCollision> exported = shipped.get();
        if (exported->modelled && exported->refusals.empty()) {
            landed.index = std::make_shared<const CollisionIndex>(exported->solver);
            return landed;
        }
        const std::optional<ui::EditorController::CollisionBodyRefs> bodies = ui::EditorController::collision_bodies_in(*copy->document);
        ui::CollisionRead read = ui::read_collision(*bodies->bvh, *bodies->physics, std::move(decode));
        landed.index = std::make_shared<const CollisionIndex>(ui::collision_surface(read), ui::stock_basis(*exported));
        landed.decode = std::move(read.decode);
        return landed;
    });
    return {nullptr, true};
}

}  // namespace echo::agent

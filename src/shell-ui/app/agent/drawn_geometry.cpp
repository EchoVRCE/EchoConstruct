#include "agent/drawn_geometry.hpp"

#include <algorithm>
#include <cmath>

#include <echo/renderer/affine.hpp>
#include <echo/renderer/face_pick.hpp>

#include "agent/spatial_math.hpp"

namespace echo::agent {

namespace {

// Every placement is drawn at its actor's world transform (SceneData::placement_actor), so the model's own space
// is the actor's frame. Null for a read-only layer's placement.
const render::Affine* placement_world(const render::LiveScene& live, u32 placement) {
    const render::SceneData& scene = live.scene();
    if (placement >= scene.placement_actor.size()) return nullptr;
    const u32 actor = scene.placement_actor[placement];
    return actor < scene.actor_world.size() ? &scene.actor_world[actor] : nullptr;
}

std::array<Vec3, 3> world_corners(const render::ModelFaces& faces, u32 triangle, const render::Affine& world) {
    std::array<Vec3, 3> c = faces.corners(triangle);
    for (Vec3& p : c) p = render::affine_point(world, p);
    return c;
}

std::optional<u32> model_triangle(const render::ModelFaces& faces, u32 mesh_row, u32 row_triangle) {
    for (const render::FaceDraw& d : faces.draws())
        if (d.mesh_row == mesh_row && row_triangle >= d.row_triangle_base && row_triangle - d.row_triangle_base < d.triangle_count)
            return d.first_triangle + (row_triangle - d.row_triangle_base);
    return std::nullopt;
}

std::span<const u32> placements_of_row(const render::LiveScene& live, const ActorRow& row) {
    const u32 actor = live.actor_index(row.id);
    return actor == render::LiveScene::kNone ? std::span<const u32>{} : live.placements_of(actor);
}

}  // namespace

bool triangle_overlaps_box(const std::array<Vec3, 3>& tri, const Aabb& box) noexcept {
    const Vec3 c = center_of(box), h = half_of(box);
    const Vec3 v[3] = {tri[0] - c, tri[1] - c, tri[2] - c};
    const Vec3 e[3] = {v[1] - v[0], v[2] - v[1], v[0] - v[2]};
    const auto separated = [&](Vec3 axis) {
        const f32 p0 = dot(axis, v[0]), p1 = dot(axis, v[1]), p2 = dot(axis, v[2]);
        const f32 r = h.x * std::fabs(axis.x) + h.y * std::fabs(axis.y) + h.z * std::fabs(axis.z);
        return std::min({p0, p1, p2}) > r || std::max({p0, p1, p2}) < -r;
    };
    const Vec3 units[3] = {{1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}, {0.f, 0.f, 1.f}};
    for (const Vec3& u : units)
        if (separated(u)) return false;
    if (separated(cross(e[0], e[1]))) return false;
    for (const Vec3& u : units)
        for (const Vec3& edge : e)
            if (separated(cross(u, edge))) return false;
    return true;
}

std::optional<RayHit> DrawnGeometry::raycast(Vec3 origin, Vec3 dir, f32 max) const {
    const Vec3 unit = normalized(dir);
    if (length(unit) == 0.f || max <= 0.f) return std::nullopt;
    const auto hit = live_->pick(render::Ray{origin, unit}, nullptr, drawn_pick_filter());
    if (!hit || hit->distance > max) return std::nullopt;
    RayHit out{std::nullopt, hit->distance, hit->point, {}};
    out.row = row_of_picked(*live_, *snap_, hit->actor);
    if (hit->mesh_row == render::MeshBatch::kNoMeshRow) return out;
    const auto faces = live_->model_faces(hit->placement);
    const render::Affine* world = placement_world(*live_, hit->placement);
    if (!faces || !world) return out;
    if (const auto t = model_triangle(*faces, hit->mesh_row, hit->triangle)) {
        const std::array<Vec3, 3> c = world_corners(*faces, *t, *world);
        Vec3 n = normalized(cross(c[1] - c[0], c[2] - c[0]));
        if (dot(n, unit) > 0.f) n = n * -1.f;
        out.normal = n;
        out.material = faces->draws()[faces->draw_of(*t)].material;
    }
    return out;
}

bool DrawnGeometry::intersects_box(const ActorRow& row, const Aabb& box) const {
    if (!overlaps(row.bounds, box)) return false;
    if (g_mutant_geometry_bounds_only) return true;
    bool             drawn = false;
    std::vector<u32> near;
    for (const u32 placement : placements_of_row(*live_, row)) {
        if (live_->is_marker(placement)) continue;
        const auto faces = live_->model_faces(placement);
        const render::Affine* world = placement_world(*live_, placement);
        if (!faces || !world) continue;
        drawn = true;
        if (!overlaps(live_->world_bounds(placement), box)) continue;
        // The world box's corners in the model's space bound the triangles the pick BVH has to offer.
        render::Affine to_model;
        if (render::affine_inverse(*world, to_model)) {
            Aabb local{{INFINITY, INFINITY, INFINITY}, {-INFINITY, -INFINITY, -INFINITY}};
            for (int k = 0; k < 8; ++k) {
                const Vec3 p = render::affine_point(to_model, {k & 1 ? box.hi.x : box.lo.x, k & 2 ? box.hi.y : box.lo.y, k & 4 ? box.hi.z : box.lo.z});
                local = {{std::min(local.lo.x, p.x), std::min(local.lo.y, p.y), std::min(local.lo.z, p.z)},
                         {std::max(local.hi.x, p.x), std::max(local.hi.y, p.y), std::max(local.hi.z, p.z)}};
            }
            faces->triangles_in_box(local.lo, local.hi, near);
        } else {
            near.resize(faces->triangle_count());
            for (u32 t = 0; t < faces->triangle_count(); ++t) near[t] = t;
        }
        for (const u32 t : near) {
            const std::array<Vec3, 3> c = world_corners(*faces, t, *world);
            const Aabb tri_box{{std::min({c[0].x, c[1].x, c[2].x}), std::min({c[0].y, c[1].y, c[2].y}), std::min({c[0].z, c[1].z, c[2].z})},
                               {std::max({c[0].x, c[1].x, c[2].x}), std::max({c[0].y, c[1].y, c[2].y}), std::max({c[0].z, c[1].z, c[2].z})}};
            if (overlaps(tri_box, box) && triangle_overlaps_box(c, box)) return true;
        }
    }
    return !drawn;   // bounds already overlap
}

bool DrawnGeometry::current(const ActorRow& row) const {
    std::optional<Aabb> drawn_box;
    bool                has_faces = false;
    for (const u32 placement : placements_of_row(*live_, row)) {
        if (placement >= live_->document_placements()) break;   // the rows' bounds merge the same placements
        const Aabb b = live_->world_bounds(placement);
        drawn_box = drawn_box ? merged(*drawn_box, b) : b;
        has_faces = has_faces || (!live_->is_marker(placement) && live_->model_faces(placement) != nullptr);
    }
    if (!has_faces || !drawn_box) return false;
    constexpr f32 kSame = 1e-3f;
    const Vec3 dlo = drawn_box->lo - row.bounds.lo, dhi = drawn_box->hi - row.bounds.hi;
    return std::max({std::fabs(dlo.x), std::fabs(dlo.y), std::fabs(dlo.z), std::fabs(dhi.x), std::fabs(dhi.y), std::fabs(dhi.z)}) <= kSame;
}

std::optional<f32> DrawnGeometry::crossing(const ActorRow& row, Vec3 origin, Vec3 dir, f32 max) const {
    const Vec3 unit = normalized(dir);
    std::optional<f32> best;
    for (const u32 placement : placements_of_row(*live_, row)) {
        if (live_->is_marker(placement)) continue;
        const auto hit = live_->pick_face(render::Ray{origin, unit}, placement);
        if (hit && hit->distance <= max && (!best || hit->distance < *best)) best = hit->distance;
    }
    return best;
}

std::string DrawnGeometry::source_key(const ActorRow& row) const {
    const render::MeshScene& mesh = live_->mesh();
    for (const u32 placement : placements_of_row(*live_, row)) {
        if (live_->is_marker(placement)) continue;
        const std::span<const render::MeshBatch> batches = live_->group_batches(placement);
        if (batches.empty()) continue;
        u64 triangles = 0;
        for (const render::MeshBatch& b : batches) triangles += b.index_count / 3;
        const auto group = batches.data() - mesh.batches.data();
        return "mesh:" + std::to_string(group) + ":" + std::to_string(triangles);
    }
    return {};
}

}  // namespace echo::agent

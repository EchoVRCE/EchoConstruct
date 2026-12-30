#include "agent/spatial.hpp"

#include <algorithm>

#include <echo/renderer/live_scene.hpp>

#include "agent/spatial_math.hpp"
#include "agent/where.hpp"

namespace echo::agent {

namespace {
bool excluded(std::span<const u32> exclude, u32 row) { return std::find(exclude.begin(), exclude.end(), row) != exclude.end(); }
}  // namespace

std::optional<RayHit> SpatialQueries::raycast(Vec3 origin, Vec3 dir, f32 max, std::span<const u32> exclude) const {
    const Vec3 unit = normalized(dir);
    if (length(unit) == 0.f || max <= 0.f) return std::nullopt;
    // Sky and backdrop shells enclose the arena; a surface query never lands on them.
    const auto hit = snap_->bvh().raycast(origin, unit, max, [&](u32 item) {
        return (snap_->rows()[item].tags & kTagBackdrop) != 0 || excluded(exclude, item);
    });
    if (!hit) return std::nullopt;
    return RayHit{hit->item, hit->t, origin + unit * hit->t, hit->normal};
}

std::vector<u32> SpatialQueries::overlap(const Aabb& box, std::span<const u32> exclude) const {
    std::vector<u32> found;
    snap_->bvh().overlap(box, found);
    std::erase_if(found, [&](u32 row) { return excluded(exclude, row); });
    std::sort(found.begin(), found.end());
    return found;
}

std::vector<std::pair<u32, f32>> SpatialQueries::nearest(Vec3 point, u32 k, const Where* filter) const {
    if (!filter) return snap_->bvh().nearest(point, k);
    return snap_->bvh().nearest(point, k, [&](u32 row) { return row_matches(*snap_, snap_->row(row), *filter); });
}

bool SpatialQueries::line_of_sight(Vec3 a, Vec3 b, std::span<const u32> exclude) const {
    const f32 span = length(b - a);
    if (span <= 1e-4f) return true;
    return !raycast(a, b - a, span, exclude).has_value();
}

render::PickFilter drawn_pick_filter() noexcept {
    render::PickFilter f;
    f.markers        = mutant_visual_hits_markers;
    f.hidden_in_game = mutant_visual_hits_markers;
    return f;
}

std::optional<u32> row_of_picked(const render::LiveScene& live, const SceneSnapshot& snap, ActorId actor) {
    const u32   index   = live.actor_index(actor);
    const auto& nodeids = live.scene().actor_nodeids;
    if (index == render::LiveScene::kNone || index >= nodeids.size()) return std::nullopt;
    return snap.find_actor(nodeids[index], actor);
}

std::optional<RayHit> visual_raycast(const render::LiveScene& live, const SceneSnapshot& snap, Vec3 origin, Vec3 dir, f32 max) {
    const Vec3 unit = normalized(dir);
    if (length(unit) == 0.f) return std::nullopt;
    const auto hit = live.pick(render::Ray{origin, unit}, nullptr, drawn_pick_filter());
    if (!hit || hit->distance > max) return std::nullopt;
    return RayHit{row_of_picked(live, snap, hit->actor), hit->distance, hit->point, {}};
}

}  // namespace echo::agent

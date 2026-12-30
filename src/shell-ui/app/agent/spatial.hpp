#pragma once
// Spatial queries over a snapshot (MCP_DESIGN 11.2). Bounds queries run on any thread against the snapshot's BVH;
// the visual raycast reads the viewport's LiveScene and so runs on the main thread.
#include <functional>
#include <optional>
#include <span>
#include <vector>

#include "agent/scene_index.hpp"

namespace echo::render {
class LiveScene;
struct PickFilter;
}

namespace echo::agent {

struct Where;

struct RayHit {
    std::optional<u32> row;      // empty for geometry no actor owns (a read-only layer)
    f32                distance{};
    Vec3               point{};
    Vec3               normal{};   // zero when unknown (a ray starting inside a box)
    std::optional<u64> material;   // the hit draw's material (drawn-triangle hits)
};

// A raycast against rendered triangles; `dir` is unit length.
using VisualRaycast = std::function<std::optional<RayHit>(Vec3 origin, Vec3 dir, f32 max)>;

class DrawnGeometry;

class SpatialQueries {
public:
    // `drawn`: the viewport's triangles, given only on the main thread; placement confirms box overlaps and finds
    // surfaces inside concave pieces with them.
    explicit SpatialQueries(const SceneSnapshot& snap, const DrawnGeometry* drawn = nullptr) : snap_(&snap), drawn_(drawn) {}
    const SceneSnapshot& snapshot() const noexcept { return *snap_; }
    const DrawnGeometry* drawn() const noexcept { return drawn_; }

    // The nearest row box along the ray within `max` metres (`dir` is normalised here).
    std::optional<RayHit> raycast(Vec3 origin, Vec3 dir, f32 max, std::span<const u32> exclude = {}) const;
    std::vector<u32> overlap(const Aabb&, std::span<const u32> exclude = {}) const;
    std::vector<std::pair<u32, f32>> nearest(Vec3 point, u32 k, const Where* filter = nullptr) const;
    // True when no row box (other than `exclude`) blocks the segment a-b.
    bool line_of_sight(Vec3 a, Vec3 b, std::span<const u32> exclude = {}) const;

private:
    const SceneSnapshot* snap_;
    const DrawnGeometry* drawn_;
};

inline bool mutant_visual_hits_markers = false;   // visual rays stop on marker cubes and batches the game hides

// What every visual ray may hit: the drawn batches only. Marker cubes (actors without a mesh: zones, spawns,
// triggers) and batches the game does not draw at rest are editor-only.
render::PickFilter drawn_pick_filter() noexcept;

// The snapshot row of the actor a pick hit, by (nodeid, ActorId): a nodeid alone may name a twin.
std::optional<u32> row_of_picked(const render::LiveScene&, const SceneSnapshot&, ActorId);

// LiveScene::pick with drawn_pick_filter, mapped back to snapshot rows. Main thread only.
std::optional<RayHit> visual_raycast(const render::LiveScene&, const SceneSnapshot&, Vec3 origin, Vec3 dir, f32 max);

}  // namespace echo::agent

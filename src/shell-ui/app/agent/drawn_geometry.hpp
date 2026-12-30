#pragma once
// The viewport's drawn triangles for agent queries: rays that see what the game draws (with the hit face's normal
// and material), triangle-level box tests and per-object crossings. Reads LiveScene, so main thread only.
#include <array>
#include <optional>
#include <string>

#include <echo/renderer/live_scene.hpp>

#include "agent/scene_index.hpp"
#include "agent/spatial.hpp"

namespace echo::agent {

// must-fail arm: intersects_box answers from bounds alone.
inline bool g_mutant_geometry_bounds_only = false;

// Exact triangle-box overlap (separating axes).
bool triangle_overlaps_box(const std::array<Vec3, 3>& tri, const Aabb& box) noexcept;

class DrawnGeometry {
public:
    DrawnGeometry(const render::LiveScene& live, const SceneSnapshot& snap) : live_(&live), snap_(&snap) {}

    // The nearest drawn triangle within `max`; normal faces the ray; `material` is the hit draw's material.
    std::optional<RayHit> raycast(Vec3 origin, Vec3 dir, f32 max) const;
    // Any drawn triangle of the row crosses the box; a row that draws nothing (a zone, a spawn) uses its bounds.
    bool intersects_box(const ActorRow&, const Aabb&) const;
    // The row draws triangles and the viewport drew them where the row's bounds say; false for a row an earlier
    // op of the batch moved, which the viewport has not redrawn yet.
    bool current(const ActorRow&) const;
    // The nearest crossing of the ray with this row's drawn triangles alone, within `max`.
    std::optional<f32> crossing(const ActorRow&, Vec3 origin, Vec3 dir, f32 max) const;
    // Rows drawing the same mesh share a key ("mesh:<group>:<triangles>"); empty when the row draws nothing.
    std::string source_key(const ActorRow&) const;

private:
    const render::LiveScene* live_;
    const SceneSnapshot*     snap_;
};

}  // namespace echo::agent

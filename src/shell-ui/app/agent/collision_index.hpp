#pragma once
// The level's collision for agent queries: the solver triangles the export ships (ui::read_shipped_collision), in the
// picking BVH. Immutable once built, so any thread may read it.

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <echo/codecs/collision_slabs.hpp>
#include <echo/renderer/box_bvh.hpp>

#include "agent/spatial.hpp"

namespace echo::ui {
class EditorController;
}

namespace echo::agent {

class CollisionIndex {
public:
    // Triangles without area are dropped. `basis` is empty for the export's collision, else why the stock files.
    explicit CollisionIndex(std::vector<codecs::Triangle> triangles, std::string basis = {});

    const std::string& basis() const noexcept { return basis_; }

    std::size_t size() const noexcept { return triangles_.size(); }
    std::span<const codecs::Triangle> triangles() const noexcept { return triangles_; }

    // The nearest crossing within `max` (two-sided); the normal faces the ray and `row` is empty.
    std::optional<RayHit> raycast(Vec3 origin, Vec3 dir, f32 max) const;
    u32 touching(const Aabb& box) const;                 // triangles crossing the box
    u32 touching_sphere(Vec3 centre, f32 radius) const;  // triangles within radius of the centre
    // The closest collision point within `max` metres, and its distance.
    std::optional<std::pair<Vec3, f32>> nearest(Vec3 point, f32 max) const;

private:
    std::vector<codecs::Triangle> triangles_;
    render::BoxBvh                bvh_;
    std::string                   basis_;
};

struct CollisionLookup {
    std::shared_ptr<const CollisionIndex> index;   // null while building or when the level has no collision
    bool                                  building{};
};
// The open document's index, rebuilt on a worker after every published change (what ships follows props and imports);
// never waits.
// Main thread only.
CollisionLookup current_collision_index(ui::EditorController&);

}  // namespace echo::agent

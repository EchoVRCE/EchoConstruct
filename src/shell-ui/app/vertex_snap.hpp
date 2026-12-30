#pragma once
// The placement math that needs no Shell: vertex snap over a LiveScene pick, and the random turn, size and surface
// alignment of placement_vary.hpp. placement_vary_tests compiles this half alone.
#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <echo/renderer/live_scene.hpp>

#include "placement_vary.hpp"

namespace echo::shell {

// The triangle's corner nearest `point`; none when the triangle has no area, so the snap keeps the hit point.
std::optional<Vec3> nearest_vertex(const std::array<Vec3, 3>& tri, Vec3 point);

enum class SnapSource : u8 { Vertex, Corner, HitPoint };   // Corner: the object's box, where the hit has no triangle

struct VertexSnapTarget {
    Vec3       point{};
    SnapSource source{};
    ActorId    actor{};
};

// What the ray snaps to among what `view` lets the viewport pick. Hidden and locked objects and `dragged` (sorted)
// are never candidates.
std::optional<VertexSnapTarget> vertex_snap_target(const render::LiveScene&, const render::Ray&, render::PickFilter view,
                                                   std::span<const ActorId> dragged);

// splitmix64: a session's seed, logged in each varied placement's Info, replays its placements.
class VaryRng {
public:
    explicit VaryRng(u64 seed) noexcept;
    u64 seed() const noexcept { return seed_; }
    u64 next() noexcept;
    f32 unit() noexcept;   // [0, 1)

private:
    u64 seed_;
    u64 state_;
};

// Props, kits and effects vary. Gameplay objects, lights, sounds, zones, probes and decals place exactly as asked.
bool               vary_applies(AddItem);
PlacementVariation vary_placement(const PlacementVary&, VaryRng&, const AddPlace&, AddItem);
// The pose turned by yaw_deg about world up, then tilted so its up axis is `up`, its scale times `scale`.
Trs                apply_variation(Trs pose, const PlacementVariation&);
// "Turned 135°, size 1.04, aligned to the surface (random seed 2716057)"; "" when the variation is identity.
std::string        variation_info(const PlacementVariation&, u64 seed);

void set_snap_mutant(std::string_view name);   // include-hidden: hidden objects stay snap candidates
void set_vary_mutant(std::string_view name);   // unseeded: VaryRng ignores its seed

}  // namespace echo::shell

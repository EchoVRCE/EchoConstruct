#include "ui/opening_spot.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>

#include <echo/document-model/document.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/renderer/affine.hpp>
#include <echo/renderer/live_scene.hpp>

namespace echo::ui {
namespace {

constexpr f32 kEyeHeight = 1.6f;
constexpr f32 kFarEnough = 60.f;
constexpr f32 kElbowRoom = 1.5f;   // to the nearest surface ahead
constexpr f32 kTurns[] = {-0.9f, -0.6f, -0.3f, 0.f, 0.3f, 0.6f, 0.9f};
constexpr int kLeastWalls = 5;   // of kTurns: fewer, and the spawn point stands in the open

f32 free_way(const render::LiveScene& scene, Vec3 from, Vec3 direction) {
    render::PickFilter what_players_see;
    what_players_see.markers = false;
    what_players_see.hidden_in_game = false;
    const auto hit = scene.pick({from, direction}, nullptr, what_players_see);
    return hit ? std::min(hit->distance, kFarEnough) : kFarEnough;
}

}  // namespace

std::optional<OpeningSpot> opening_spot(const model::Document& doc, const render::LiveScene& scene) {
    using model::gameplay::Team;
    const model::gameplay::Gameplay pieces = model::gameplay::read_gameplay(doc);
    if (!pieces.goals.empty() || pieces.trigger_bindings > 0 || (pieces.count(Team::Blue) > 0 && pieces.count(Team::Orange) > 0)) return std::nullopt;
    const auto&                world = scene.scene().actor_world;
    std::optional<OpeningSpot> best;
    f32                        best_seen = 0.f;
    for (const model::gameplay::Spawn& spawn : pieces.spawns) {
        const auto at = static_cast<std::size_t>(std::ranges::find(doc.actors, spawn.actor, &model::Actor::id) - doc.actors.begin());
        if (at >= world.size()) continue;
        Vec3      ahead = render::affine_vector(world[at], {0.f, 0.f, 1.f});   // a spawned player looks along +Z
        const f32 length = std::hypot(ahead.x, ahead.z);
        if (length < 1e-3f) continue;
        ahead = {ahead.x / length, 0.f, ahead.z / length};
        const Vec3 feet = render::affine_translation(world[at]);
        const Vec3 eye{feet.x, feet.y + kEyeHeight, feet.z};
        if (free_way(scene, eye, ahead) < kElbowRoom) continue;
        f32 seen = 0.f;
        int walls = 0;
        for (const f32 turn : kTurns) {
            const f32 across = std::sqrt(1.f + turn * turn);
            const f32 way = free_way(scene, eye, {(ahead.x - ahead.z * turn) / across, 0.f, (ahead.z + ahead.x * turn) / across});
            if (way >= kFarEnough) continue;   // a gap shows nothing
            seen += way;
            ++walls;
        }
        if (walls < kLeastWalls || seen <= best_seen) continue;
        best = OpeningSpot{eye, ahead};
        best_seen = seen;
    }
    return best;
}

}  // namespace echo::ui

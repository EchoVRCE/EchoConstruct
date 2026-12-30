#pragma once

#include <optional>

#include <echo/foundation/primitives.hpp>

namespace echo::model {
struct Document;
}
namespace echo::render {
class LiveScene;
}

namespace echo::ui {

struct OpeningSpot {
    Vec3 eye{};
    Vec3 ahead{};   // unit, level
};

// What a player sees at a spawn point of a social map: the one with the most open space before it and walls around that
// space. nullopt without such a spawn point, and on a map with goals, teams or combat.
std::optional<OpeningSpot> opening_spot(const model::Document&, const render::LiveScene&);

}  // namespace echo::ui

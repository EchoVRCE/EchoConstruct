#pragma once

#include <echo/document-model/document.hpp>
#include <optional>
#include <vector>

namespace echo::ui {

// Imported models and copies take their lighting from the editor's bake, where the sun reaches a static prop
// only if its light groups meet the prop's. Stock arenas put the sun in a group no static prop carries (their
// stock props keep the lighting baked into the level), so a new object there gets no sun at all.
inline constexpr const char* kSunMissesNewObjects =
    "This level's sun doesn't light new objects: set the sun's light groups to All, or add lights.";

// The sun's light groups; nullopt when the level has no sun.
std::optional<u32> sun_light_mask(const model::Document&);

// The light the bake gives the baked sun shadow (DirOcc): the sun-flagged light, else the first baked
// directional light. nullopt when there is none.
std::optional<LightId> primary_sun(const model::Document&);

// A static prop of an imported model, or a copy of a stock prop: lit by the editor's bake, not the stock one.
bool is_new_static(const model::Document&, const model::Actor&);

// The new static props the sun misses, in canonical order. Empty when the level has no sun.
std::vector<ActorId> new_statics_the_sun_misses(const model::Document&);

// Whether `actor` is a new static prop the sun misses.
bool sun_misses_new_static(const model::Document&, const model::Actor&);

}  // namespace echo::ui

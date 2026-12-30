#pragma once
// BAKE_LIGHTS_AUTHORING §7.7: what a light added from the editor starts as. The brightness medians are the stock
// corpus's (light_ops_tests re-derives them from the 626 scene files and fails when they drift).
#include <optional>
#include <string>

#include <echo/document-model/scene_lights.hpp>
#include <echo/spec-registry/light_prototypes.hpp>

namespace echo::ui {

// The median stock intensity of each class (the lower middle row when the count is even, so it is a stock value).
inline constexpr f32 kStockPointIntensityMedian = 5.f;
inline constexpr f32 kStockSpotIntensityMedian  = 40.f;
inline constexpr f32 kStockSunIntensityMedian   = 5.f;

struct LightDefault {
    Rgb  colour_srgb;
    f32  intensity;
    f32  range, fade_range;
    f32  cone_outer_deg, cone_inner_deg;   // spots only
    u32  atten_exponent;
    bool baked_shadow, live_shadow;
};
const LightDefault& light_default(LightKind) noexcept;   // a directional takes the sun's

// The prototype a new light of this kind and use starts from: Baked only points and spots take baked_point and
// baked_spot (LL item 7), a sun takes sun, a second directional takes directional.
registry::LightPrototypeKind new_light_prototype(LightKind, model::LightUse, bool sun) noexcept;

// A new light: its prototype's row, light_default's fields, the use mode and the engine id. Pose, owner and
// LightId are the caller's (the journal writes the pose bytes and the id).
Result<model::SceneLight> new_scene_light(LightKind, model::LightUse, bool sun, std::string name, u64 engine_id);

// The light an open floor needs for the level's own look (exposure, tone curve, tints) to show a new grey shape clearly
// lit in the sun, half as bright in shadow, and grey in both: a sky, and a sun 50 degrees up. One brightness for every
// level would be 25 times too much under the arena's exposure. Nothing when the preview cannot evaluate the look.
inline constexpr f32 kNewSunPitch = 0.87266463f;   // 50 degrees below the horizon, the way the light travels
struct OpenAirLight {
    Rgb sky_radiance;
    Rgb sun_colour_linear;
    f32 sun_intensity{};
};
std::optional<OpenAirLight> open_air_light(const model::Document&);

// The sun of a blank map that lights the floor far past white, as blanks made before open_air_light all have; nullptr
// for every other map. The pointer is into the Document.
const model::SceneLight* overbright_blank_sun(const model::Document&);

// The intensity at which a new point or spot lights a shape as brightly as that sun does: a point at 3 m of its 8 m
// range, a spot at 6 m of its 12 m. Nothing when open_air_light has nothing.
std::optional<f32> lamp_intensity(const model::Document&, const model::LightFields&);

// LOSTSPOT load-time fix: an added point or spot saved before new_scene_light cleared the prototype's near window
// starts its light at or past its range and lights nothing; its window now opens at the lamp. Added means its engine
// id is not a stored scene light's; stock lights keep theirs. Returns how many changed; a second call changes none.
std::size_t start_added_lights_at_the_lamp(model::Document&);

// Plain words for the panels: "Point", "Spot", "Sun", "Directional"; "live and in the bake", ...
std::string light_kind_word(const model::SceneLight&);
std::string light_use_words(model::LightUse);
// What the bake does with a light of this use (the Inspector's "Effective bake" line).
std::string light_bake_words(model::LightUse);
// The same for a directional light: only the level's primary sun gets a baked shadow (DirOcc).
std::string directional_bake_words(model::LightUse, bool primary_sun);

Rgb srgb_to_linear(Rgb) noexcept;
Rgb linear_to_srgb(Rgb) noexcept;

// Off (light_ops_tests --mutant second-sun-refuses): ticking the sun on a second light is refused LIGHT.SUN_COUNT
// again instead of handing the sun over.
void set_sun_handover_for_test(bool on);

}  // namespace echo::ui

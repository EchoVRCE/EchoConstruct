#include <ui/light_defaults.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <unordered_set>

#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/scene_emit.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/importers/model_import.hpp>
#include <echo/renderer/look_constants.hpp>
#include <ui/mesh_source.hpp>

namespace echo::ui {
namespace {

constexpr u32 kAllLightMask = 0xFFFF;
constexpr Rgb kWarmWhite{1.00f, 0.92f, 0.82f};
constexpr Rgb kSunWhite{1.00f, 0.97f, 0.90f};

constexpr LightDefault kPoint{kWarmWhite, kStockPointIntensityMedian, 8.f, 8.f, 0.f, 0.f, 2, true, false};
constexpr LightDefault kSpot{kWarmWhite, kStockSpotIntensityMedian, 12.f, 12.f, 60.f, 45.f, 2, true, false};
constexpr LightDefault kSun{kSunWhite, kStockSunIntensityMedian, 0.f, 0.f, 0.f, 0.f, 2, false, true};

f32 srgb_channel_to_linear(f32 c) noexcept {
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}
f32 linear_channel_to_srgb(f32 c) noexcept {
    return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.f / 2.4f) - 0.055f;
}

}  // namespace

const LightDefault& light_default(LightKind kind) noexcept {
    switch (kind) {
        case LightKind::Spot: return kSpot;
        case LightKind::Directional: return kSun;
        default: return kPoint;
    }
}

registry::LightPrototypeKind new_light_prototype(LightKind kind, model::LightUse use, bool sun) noexcept {
    const bool baked_only = use == model::LightUse::BakedOnly;
    switch (kind) {
        case LightKind::Spot: return baked_only ? registry::LightPrototypeKind::baked_spot : registry::LightPrototypeKind::spot;
        case LightKind::Directional: return sun ? registry::LightPrototypeKind::sun : registry::LightPrototypeKind::directional;
        default: return baked_only ? registry::LightPrototypeKind::baked_point : registry::LightPrototypeKind::point;
    }
}

Result<model::SceneLight> new_scene_light(LightKind kind, model::LightUse use, bool sun, std::string name, u64 engine_id) {
    model::SceneLight light;
    light.name = std::move(name);
    light.row = registry::light_prototype(new_light_prototype(kind, use, sun)).bytes;
    std::memcpy(light.row.data() + model::kLightEngineIdOffset, &engine_id, sizeof engine_id);

    const Status used = model::set_use(light, use);
    if (!used.ok()) return Result<model::SceneLight>(std::vector<Diagnostic>(used.diagnostics().begin(), used.diagnostics().end()));

    const LightDefault& d = light_default(kind);
    model::LightFields f = model::read_fields(light);
    f.colour_linear = srgb_to_linear(d.colour_srgb);
    f.intensity = d.intensity;
    f.sun = sun;
    if (kind == LightKind::Directional) {
        f.live_shadow = sun;   // a directional's shadow flag makes it the primary; only the sun takes it
    } else {
        f.baked_shadow = d.baked_shadow;
        f.live_shadow = d.live_shadow;
        f.range = d.range;
        f.fade_range = d.fade_range;
        f.atten_exponent = d.atten_exponent;
        // The prototype keeps its source row's near window: the stock spot's opens 35 m down its axis, past the
        // default 12 m range, so a new spot would light nothing, live or baked.
        f.offset_start = 0.f;
    }
    if (kind == LightKind::Spot) {
        f.cone_outer_deg = d.cone_outer_deg;
        f.cone_inner_deg = d.cone_inner_deg;
        // The spot prototype's mask (2) reaches dynamic models only, and statics carry bit 0, so a spot
        // added for a prop would never light it. Stock spots that light statics carry 0xFFFF, as points do.
        f.light_mask = kAllLightMask;
    }
    const Status written = model::write_fields(light, f);
    if (!written.ok()) return Result<model::SceneLight>(std::vector<Diagnostic>(written.diagnostics().begin(), written.diagnostics().end()));
    return light;
}

namespace {

// The look the map is seen in (game_post_effects), judged without the level's name.
std::optional<render::ResolvedLook> shown_look(const model::Document& doc) {
    if (!doc.level.own_post_effects && body_swap_actors(doc).empty()) return render::resolve_look(render::engine_default_look());
    const auto look = std::ranges::find(doc.resources, model::ResourceKind::PostProcessSettings, &model::Resource::kind);
    if (look == doc.resources.end()) return std::nullopt;
    const auto* body = std::get_if<model::PostProcessBody>(&look->body);
    render::LookConstants constants;
    std::string           error;
    if (body == nullptr || !render::decode_look_constants(body->raw, constants, error)) return std::nullopt;
    render::ResolvedLook shown = render::resolve_look(constants);
    if (!shown.apply) return std::nullopt;
    return shown;
}

// The scene colour the look shows as this grey. Each step moves every channel towards it; the look's own tints and
// colour offsets mix the channels only a little, so the steps settle.
Rgb scene_shown_as(f32 grey, const render::ResolvedLook& look) {
    render::LinearRgb scene{grey, grey, grey};
    const auto step = [grey](f32& channel, f32 shown) { channel *= std::pow(std::clamp(grey / std::max(shown, 1e-4f), 0.5f, 2.f), 0.7f); };
    for (int i = 0; i < 80; ++i) {
        const render::LinearRgb shown = render::graded(scene, look);
        step(scene.r, shown.r);
        step(scene.g, shown.g);
        step(scene.b, shown.b);
    }
    return {scene.r, scene.g, scene.b};
}

constexpr f32 kPi = 3.14159265f;
// A new shape's top in the sun, and in shadow, as the screen shows them (linear).
constexpr f32 kShapeInSun = 0.42f, kShapeInShadow = 0.17f;

Rgb white_radiance(f32 shape_shown, const render::ResolvedLook& look) {
    // A look tints dark and light greys differently: neutral between a shape and the darker floor suits both.
    const Rgb neutral = scene_shown_as(0.75f * shape_shown, look);
    const f32 white = scene_shown_as(shape_shown, look).g / (neutral.g * importers::kDefaultImportAlbedo);
    return {neutral.r * white, neutral.g * white, neutral.b * white};
}

}  // namespace

std::optional<OpenAirLight> open_air_light(const model::Document& doc) {
    const std::optional<render::ResolvedLook> look = shown_look(doc);
    if (!look) return std::nullopt;
    const Rgb lit = white_radiance(kShapeInSun, *look), sky = white_radiance(kShapeInShadow, *look);
    const Rgb sun{std::max(lit.r - sky.r, 0.f), std::max(lit.g - sky.g, 0.f), std::max(lit.b - sky.b, 0.f)};
    const f32 strongest = std::max({sun.r, sun.g, sun.b});
    if (!(strongest > 0.f)) return std::nullopt;
    return OpenAirLight{sky, {sun.r / strongest, sun.g / strongest, sun.b / strongest}, strongest * kPi / std::sin(kNewSunPitch)};
}

const model::SceneLight* overbright_blank_sun(const model::Document& doc) {
    if (!codecs::stock_world_removed(doc)) return nullptr;
    for (const model::SceneLight& light : doc.lights) {
        const model::LightFields f = model::read_fields(light);
        if (!f.sun || (f.light_mask & 1u) == 0) continue;
        const std::optional<OpenAirLight> open_air = open_air_light(doc);
        return open_air && f.intensity > 3.f * open_air->sun_intensity ? &light : nullptr;
    }
    return nullptr;
}

std::optional<f32> lamp_intensity(const model::Document& doc, const model::LightFields& lamp) {
    const std::optional<render::ResolvedLook> look = shown_look(doc);
    if (!look || lamp.kind == LightKind::Directional || !(lamp.fade_range > 0.f)) return std::nullopt;
    const Rgb lit = white_radiance(kShapeInSun, *look);
    const f32 power = static_cast<f32>(lamp.atten_exponent);
    const f32 reach = lamp.fade_range * (lamp.kind == LightKind::Spot ? 0.5f : 0.375f);
    const f32 left = std::pow(reach, -power) - std::pow(lamp.fade_range, -power);
    if (!(left > 0.f)) return std::nullopt;
    return std::max({lit.r, lit.g, lit.b}) * kPi / left;
}

namespace {

bool starts_beyond_its_reach(const model::SceneLight& light) {
    const model::LightFields f = model::read_fields(light);
    return f.kind != LightKind::Directional && f.offset_start > 0.f && f.offset_start >= f.range;
}

}  // namespace

std::size_t start_added_lights_at_the_lamp(model::Document& doc) {
    if (std::none_of(doc.lights.begin(), doc.lights.end(), starts_beyond_its_reach)) return 0;
    // Without the stored scene's lights there is no telling added from stock, and stock rows must not move.
    const Result<std::vector<model::SceneLight>> stock = codecs::import_scene_lights(doc);
    if (!stock.has_value()) return 0;
    std::unordered_set<u64> stock_ids;
    for (const model::SceneLight& light : stock.value()) stock_ids.insert(model::light_engine_id(light));

    std::size_t fixed = 0;
    for (model::SceneLight& light : doc.lights) {
        if (!starts_beyond_its_reach(light) || stock_ids.contains(model::light_engine_id(light))) continue;
        constexpr f32 kAtTheLamp = 0.f;
        std::memcpy(light.row.data() + offsetof(codecs::SceneLight, offset_start), &kAtTheLamp, sizeof kAtTheLamp);
        ++fixed;
    }
    return fixed;
}

std::string light_kind_word(const model::SceneLight& light) {
    const model::LightFields f = model::read_fields(light);
    switch (f.kind) {
        case LightKind::Spot: return "Spot";
        case LightKind::Directional: return f.sun ? "Sun" : "Directional";
        default: return "Point";
    }
}

std::string light_use_words(model::LightUse use) {
    switch (use) {
        case model::LightUse::RuntimeOnly: return "live only";
        case model::LightUse::BakedOnly: return "only when the lighting is finished";
        default: return "live and when the lighting is finished";
    }
}

std::string light_bake_words(model::LightUse use) {
    switch (use) {
        case model::LightUse::RuntimeOnly: return "Shines live in the game; finishing the lighting leaves it out.";
        case model::LightUse::BakedOnly: return "Part of the finished lighting, with its bounce; it adds nothing live, so it costs the game nothing.";
        default: return "Shines live in the game; its bounce is in the finished lighting.";
    }
}

std::string directional_bake_words(model::LightUse use, bool primary_sun) {
    if (use != model::LightUse::Both) return light_bake_words(use);
    if (primary_sun) return "Shines live in the game; its shadows and bounce are in the finished lighting.";
    return "Shines live with no shadow; its bounce is in the finished lighting. Only the level's sun gets finished shadows.";
}

Rgb srgb_to_linear(Rgb c) noexcept { return {srgb_channel_to_linear(c.r), srgb_channel_to_linear(c.g), srgb_channel_to_linear(c.b)}; }
Rgb linear_to_srgb(Rgb c) noexcept { return {linear_channel_to_srgb(c.r), linear_channel_to_srgb(c.g), linear_channel_to_srgb(c.b)}; }

}  // namespace echo::ui

#pragma once
// BAKE_LIGHTS_AUTHORING §7.4 and D11, frozen by LS0; packet LV builds light_views.cpp (and light_gizmos.cpp).
// The list UI_GIZMOS's GizmoModel consumes later. Built from the Document, never from the stored scene body.
#include <optional>
#include <span>
#include <unordered_set>
#include <vector>

#include <echo/document-model/scene_lights.hpp>
#include <ui/derived_light_set.hpp>

namespace echo::ui {

struct LightView {
    LightId         id{};
    u32             row{};                 // its index in Document::lights, which is its exported row
    LightKind       kind{LightKind::Point};
    model::LightUse use{model::LightUse::Both};
    Trs             world;                 // owner applied
    Vec3            direction{};           // unit, where the light travels (orientation x +Z, E14)
    Rgb             colour_linear{};
    f32             intensity{}, range{}, cone_outer_deg{}, cone_inner_deg{};
    bool            sun{}, attached{}, derived{}, starts_off{};
};
// One per Document light, in row order. `tags` (may be null) marks derived lights. Refuses a light whose owner
// is gone, naming it.
Result<std::vector<LightView>> light_views(const model::Document&, const DerivedLightTags* tags = nullptr);
inline bool is_bake_helper(const LightView& v) noexcept { return v.derived && v.use == model::LightUse::BakedOnly; }   // BakeHelpers' rule
// The nearest light whose icon sphere (`icon_radius` m about its position) the ray meets.
std::optional<LightId> pick_light(std::span<const LightView>, Vec3 ray_origin, Vec3 ray_dir, f32 icon_radius);

}  // namespace echo::ui

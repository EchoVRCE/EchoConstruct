// BAKE_LIGHTS_AUTHORING §7.4: what the viewport draws for each Document light.
#include <ui/light_views.hpp>

#include <ui/light_gizmos.hpp>

#include <algorithm>
#include <cmath>

namespace echo::ui {

Result<std::vector<LightView>> light_views(const model::Document& doc, const DerivedLightTags* tags) {
    std::unordered_set<u64> derived;
    if (tags) {
        for (const DerivedLightTag& tag : tags->tags) derived.insert(tag.engine_id);
    }
    std::vector<LightView>  views;
    std::vector<Diagnostic> refusals;
    std::vector<Diagnostic> notes;
    views.reserve(doc.lights.size());
    for (std::size_t row = 0; row < doc.lights.size(); ++row) {
        const model::SceneLight& light = doc.lights[row];
        Result<Trs> world = model::light_world_pose(doc, light);
        if (!world.ok()) {
            refusals.insert(refusals.end(), world.diagnostics().begin(), world.diagnostics().end());
            continue;
        }
        notes.insert(notes.end(), world.diagnostics().begin(), world.diagnostics().end());
        const model::LightFields fields = model::read_fields(light);
        LightView& view = views.emplace_back();
        view.id = light.id;
        view.row = static_cast<u32>(row);
        view.kind = fields.kind;
        view.use = model::use_of(light);
        view.world = world.value();
        view.direction = light_direction(view.world.rot);
        view.colour_linear = fields.colour_linear;
        view.intensity = fields.intensity;
        view.range = fields.range;
        view.cone_outer_deg = fields.cone_outer_deg;
        view.cone_inner_deg = fields.cone_inner_deg;
        view.sun = fields.sun;
        view.attached = light.attached_to.has_value();
        view.derived = derived.contains(model::light_engine_id(light));
        view.starts_off = model::starts_off(light);
    }
    if (!refusals.empty()) return Result<std::vector<LightView>>(std::move(refusals));
    Result<std::vector<LightView>> built(std::move(views));
    for (Diagnostic& note : notes) built.add(std::move(note));
    return built;
}

BakeHelpers::BakeHelpers(const DerivedLightTags& tags) {
    for (const DerivedLightTag& tag : tags.tags) engine_ids_.insert(tag.engine_id);
}

bool BakeHelpers::contains(const model::SceneLight& light) const {
    return !engine_ids_.empty() && model::use_of(light) == model::LightUse::BakedOnly && engine_ids_.contains(model::light_engine_id(light));
}

u32 BakeHelpers::count(const model::Document& doc) const {
    return static_cast<u32>(std::ranges::count_if(doc.lights, [this](const model::SceneLight& light) { return contains(light); }));
}

std::optional<LightId> pick_light(std::span<const LightView> views, Vec3 ray_origin, Vec3 ray_dir, f32 icon_radius) {
    const f32 dir_length2 = ray_dir.x * ray_dir.x + ray_dir.y * ray_dir.y + ray_dir.z * ray_dir.z;
    if (!(dir_length2 > 0.f) || !(icon_radius > 0.f)) return std::nullopt;
    const f32 radius2 = icon_radius * icon_radius;
    std::optional<LightId> nearest;
    f32 nearest_t = INFINITY;
    for (const LightView& view : views) {
        const Vec3 to{view.world.pos.x - ray_origin.x, view.world.pos.y - ray_origin.y, view.world.pos.z - ray_origin.z};
        // t along the ray in units of |ray_dir|, so ray_dir need not be unit.
        const f32 along = (to.x * ray_dir.x + to.y * ray_dir.y + to.z * ray_dir.z) / dir_length2;
        const Vec3 closest{to.x - ray_dir.x * along, to.y - ray_dir.y * along, to.z - ray_dir.z * along};
        const f32 miss2 = closest.x * closest.x + closest.y * closest.y + closest.z * closest.z;
        if (!(miss2 <= radius2)) continue;   // also drops a NaN position
        const f32 half_chord = std::sqrt((radius2 - miss2) / dir_length2);
        f32 t = along - half_chord;   // entry point
        if (t < 0.f) t = along + half_chord;   // the ray starts inside the sphere
        if (t < 0.f || t >= nearest_t) continue;
        nearest_t = t;
        nearest = view.id;
    }
    return nearest;
}

}  // namespace echo::ui

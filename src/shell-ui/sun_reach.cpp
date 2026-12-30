#include <ui/sun_reach.hpp>

#include <algorithm>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/document-model/scene_lights.hpp>
#include <unordered_set>

namespace echo::ui {
namespace {

// The prop's own light groups, or nullopt when it is no static prop. A row without the field reaches every group.
std::optional<u32> static_light_groups(const model::Actor& actor) {
    const CsNameHash statics = codecs::system_of_type("CStaticInstanceModelCRWin10");
    for (const model::ComponentInstance& c : actor.components) {
        if (c.system != statics) continue;
        Result<model::FieldRef> ref = model::FieldAccess::resolve(c.system, "LightMaskBitFlags");
        const model::FieldValue* value = ref.ok() ? model::FieldAccess::read(c, ref.value()) : nullptr;
        const u32* own = value != nullptr ? std::get_if<u32>(&value->v) : nullptr;
        return own != nullptr ? *own : 0xFFFFu;
    }
    return std::nullopt;
}

std::optional<u64> placed_asset(const model::Actor& actor) {
    const CsNameHash sim = codecs::static_instance_system();
    static const std::optional<FieldId> asset_field = codecs::record_field_id(sim, "asset");
    if (!asset_field) return std::nullopt;
    for (const model::ComponentInstance& c : actor.components) {
        if (c.system != sim) continue;
        for (const auto& [id, value] : c.fields) {
            if (id != *asset_field) continue;
            if (const auto* asset = std::get_if<Symbol64>(&value.v)) return static_cast<u64>(*asset);
        }
    }
    return std::nullopt;
}

std::unordered_set<u64> project_mesh_names(const model::Document& doc) {
    std::unordered_set<u64> names;
    for (const model::Resource& r : doc.resources) {
        if (std::holds_alternative<model::MeshBody>(r.body)) names.insert(static_cast<u64>(r.name));
    }
    return names;
}

bool is_new_static(const std::unordered_set<u64>& project_meshes, const model::Actor& actor) {
    if (!static_light_groups(actor)) return false;
    if (codecs::rows_are_cloned(actor)) return true;
    const std::optional<u64> asset = placed_asset(actor);
    return asset && project_meshes.contains(*asset);
}

bool sun_misses(u32 sun_mask, const model::Actor& actor) {
    const std::optional<u32> groups = static_light_groups(actor);
    return groups && (*groups & sun_mask & 0xFFFFu) == 0;
}

}  // namespace

std::optional<u32> sun_light_mask(const model::Document& doc) {
    for (const model::SceneLight& light : doc.lights) {
        const model::LightFields f = model::read_fields(light);
        if (f.sun) return f.light_mask;
    }
    return std::nullopt;
}

std::optional<LightId> primary_sun(const model::Document& doc) {
    for (const model::SceneLight& light : doc.lights) {
        if (model::read_fields(light).sun) return light.id;
    }
    for (const model::SceneLight& light : doc.lights) {
        if (model::read_fields(light).kind == LightKind::Directional && model::use_of(light) != model::LightUse::RuntimeOnly) {
            return light.id;
        }
    }
    return std::nullopt;
}

// One actor, so a scan of the resources instead of building the name set (the Inspector asks every frame).
bool is_new_static(const model::Document& doc, const model::Actor& actor) {
    if (!static_light_groups(actor)) return false;
    if (codecs::rows_are_cloned(actor)) return true;
    const std::optional<u64> asset = placed_asset(actor);
    return asset && std::ranges::any_of(doc.resources, [&](const model::Resource& r) {
               return static_cast<u64>(r.name) == *asset && std::holds_alternative<model::MeshBody>(r.body);
           });
}

std::vector<ActorId> new_statics_the_sun_misses(const model::Document& doc) {
    std::vector<ActorId> missed;
    const std::optional<u32> sun = sun_light_mask(doc);
    if (!sun) return missed;
    const std::unordered_set<u64> project_meshes = project_mesh_names(doc);
    for (const model::Actor* actor : model::actors_in_canonical_order(doc)) {
        if (sun_misses(*sun, *actor) && is_new_static(project_meshes, *actor)) missed.push_back(actor->id);
    }
    return missed;
}

bool sun_misses_new_static(const model::Document& doc, const model::Actor& actor) {
    const std::optional<u32> sun = sun_light_mask(doc);
    return sun && sun_misses(*sun, actor) && is_new_static(doc, actor);
}

}  // namespace echo::ui

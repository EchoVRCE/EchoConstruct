#include <ui/blockout.hpp>

#include <algorithm>
#include <span>
#include <string>

#include <echo/importers/model_import.hpp>
#include <echo/importers/palette_index.hpp>
#include <ui/controller.hpp>
#include <ui/preflight.hpp>
#include <ui/project_assets.hpp>

namespace echo::ui {
namespace {

const ImportSource* blockout_drawn_by(const EditorController& c, const model::Actor& actor) {
    std::optional<u64> mesh = importers::static_model_of(actor);
    if (!mesh) mesh = imported_movable_model(c.document(), actor);
    if (!mesh) return nullptr;
    for (const ImportSource& s : c.import_sources()) {
        if (s.origin.blockout && std::ranges::find(s.meshes, *mesh) != s.meshes.end()) return &s;
    }
    return nullptr;
}

}  // namespace

namespace {

Status place_shape(EditorController& c, const BlockoutParams& params, const Trs& at, const std::string& name, EditorController::ImportedMaterials materials) {
    const BlockoutParams p = clamp_blockout(params);
    const Aabb bounds = blockout_bounds(p);
    ImportOrigin origin;
    origin.blockout = p;
    return c.place_imported_model(name, {blockout_mesh(p)}, std::span<const Aabb>(&bounds, 1), at, std::move(materials), std::move(origin));
}

}  // namespace

Status add_blockout(EditorController& c, const BlockoutParams& params, const Trs& at) {
    return place_shape(c, params, at, "blockout_" + std::string(blockout_shape_name(params.shape)), {});
}

Status add_blockout(EditorController& c, const BlockoutParams& params, const Trs& at, const std::string& name, const Rgb& colour) {
    EditorController::ImportedMaterials materials;
    importers::ImportedMaterial&        plain = materials.materials.emplace_back(importers::default_imported_material());
    plain.name = name;
    plain.body.bakecolor = Vec4{colour.r, colour.g, colour.b, 1.f};
    materials.part_submesh_materials = {{0}};
    return place_shape(c, params, at, name, std::move(materials));
}

bool is_blockout(const EditorController& c, const model::Actor& actor) { return blockout_drawn_by(c, actor) != nullptr; }

std::optional<PlacedBlockout> blockout_of(const EditorController& c, ActorId id) {
    const model::Actor* actor = model::find_actor(c.document(), id);
    const ImportSource* s = actor != nullptr ? blockout_drawn_by(c, *actor) : nullptr;
    if (s == nullptr) return std::nullopt;
    return PlacedBlockout{s->name, blockout_params_now(c.document(), *s).value_or(*s->origin.blockout)};
}

Status set_blockout(EditorController& c, std::string_view name, const BlockoutParams& params) {
    const auto s = std::ranges::find_if(c.import_sources(), [&](const ImportSource& r) { return r.name == name && r.origin.blockout; });
    if (s == c.import_sources().end()) {
        Status refused;
        refused.add({Severity::Blocking, "UI.BLOCKOUT.NOT_FOUND", "No blockout shape is named '" + std::string(name) + "'.", {}, {}});
        return refused;
    }
    const BlockoutParams p = clamp_blockout(params);
    if (blockout_params_now(c.document(), *s) == p) return {};
    importers::ImportedModel model;
    model.format = "blockout";
    model.parts.push_back(blockout_mesh(p));
    model.part_bounds.push_back(blockout_bounds(p));
    model.bounds = model.part_bounds.front();
    model.drop_bounds = model.bounds;
    model.vertices = model.parts.front().positions.size();
    model.triangles = model.parts.front().indices.size() / 3;
    model.meshes = 1;
    model.has_lightmap_uv = true;
    model.lightmap_uv = importers::mesh::LightmapUvOrigin::Generated;
    ImportOrigin origin = s->origin;   // reimport_model rewrites the record `s` points at
    origin.blockout = p;
    const std::string record_name = s->name;
    return c.reimport_model(record_name, model, origin);
}

}  // namespace echo::ui

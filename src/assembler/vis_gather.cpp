#include <echo/assembler/vis_gather.hpp>

#include <echo/assembler/level_script_reach.hpp>

#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/mesh_resource.hpp>
#include <echo/codecs/meshlist_resource.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/scene_emit.hpp>
#include <echo/codecs/scene_graph.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/still_placement.hpp>
#include <echo/codecs/tables.hpp>
#include <echo/codecs/ui_canvas.hpp>
#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/physics_tunables.hpp>
#include <echo/document-model/ui_canvas_edits.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/visbuild/coverage.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>

namespace echo {
namespace {

GatherFaults g_faults;

using codecs::VisibilityObject;
using Facts = std::vector<VisEditFact>;

const model::OpaqueBody* body_named(const model::Document& doc, std::string_view type_name) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(type_name)));
    for (const model::Resource& res : doc.resources) {
        if (res.kind == model::ResourceKind::Opaque && res.name == name) return std::get_if<model::OpaqueBody>(&res.body);
    }
    return nullptr;
}

std::optional<codecs::VisibilityResource> carried_pvs(const model::Document& doc) {
    const model::OpaqueBody* body = body_named(doc, codecs::visibility_emitter().type_name);
    if (body == nullptr) return std::nullopt;
    Result<std::vector<u8>> bytes = codecs::visibility_model_from_body(*body);
    if (!bytes.has_value()) return std::nullopt;
    Result<codecs::VisibilityResource> decoded = codecs::decode_visibility_resource(bytes.value());
    if (!decoded.has_value()) return std::nullopt;
    return std::move(decoded.value());
}

struct StoredScene {
    codecs::ScenePlacementModel model;
    codecs::SceneResource       scene;
};

std::optional<StoredScene> stored_scene(const model::Document& doc) {
    const model::OpaqueBody* body = body_named(doc, codecs::scene_emitter().type_name);
    if (body == nullptr) return std::nullopt;
    Result<codecs::ScenePlacementModel> model = codecs::scene_model_from_body(*body);
    if (!model.has_value()) return std::nullopt;
    Result<codecs::SceneResource> scene = codecs::decode_scene_resource(model.value().remainder);
    if (!scene.has_value()) return std::nullopt;
    return StoredScene{std::move(model.value()), std::move(scene.value())};
}

// The static instances export writes, by model_slot (emit_static_instances). Nullopt unless the slots are
// exactly 0..n-1, which the instance encoder also requires.
std::optional<std::vector<const model::Actor*>> instance_actors(const model::Document& doc) {
    const CsNameHash sim = codecs::static_instance_system();
    std::vector<std::pair<u32, const model::Actor*>> placed;
    for (const model::Actor& actor : doc.actors) {
        for (const model::ComponentInstance& c : actor.components) {
            if (c.system != sim) continue;
            const u32* slot = nullptr;
            for (const auto& [field, value] : c.fields) {
                if (field == codecs::slot_field()) slot = std::get_if<u32>(&value.v);
            }
            if (slot == nullptr) return std::nullopt;
            placed.emplace_back(*slot, &actor);
        }
    }
    std::sort(placed.begin(), placed.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<const model::Actor*> out;
    for (u32 i = 0; i < placed.size(); ++i) {
        if (placed[i].first != i) return std::nullopt;
        out.push_back(placed[i].second);
    }
    return out;
}

// The model_slot of every actor the level's static-instance table lists; nullopt when the table is missing, does
// not decode, or lists an actor twice (identity would be ambiguous). Edits keep the table live (a copy appends a
// row, a delete closes the slots up), so only the rows of imported actors can still hold stock slots.
std::optional<std::unordered_map<u64, u32>> stock_instance_slots(const model::Document& doc) {
    const model::OpaqueBody* body = body_named(doc, codecs::static_instance_emitter().type_name);
    if (body == nullptr) return std::nullopt;
    Result<std::vector<u8>> bytes = codecs::static_instance_model_from_body(*body);
    if (!bytes.has_value()) return std::nullopt;
    Result<codecs::StaticInstanceResource> table = codecs::decode_static_instance_resource(bytes.value());
    if (!table.has_value()) return std::nullopt;
    std::unordered_map<u64, u32> out;
    for (const codecs::StaticInstance& row : table.value().instances) {
        if (!out.emplace(row.actor, row.model_slot).second) return std::nullopt;
    }
    return out;
}

// 5.5a StaticInstances: each output slot inherits the stock slot of the SAME actor. `lost` are the stock slots
// whose actor no output slot holds.
struct InstanceMapping {
    std::vector<std::optional<u32>> source;
    std::vector<u32>                lost;
    std::vector<ActorNameHash>      unmapped;   // actors at a slot the stock table never had
};

std::optional<InstanceMapping> instance_mapping(const model::Document& doc, const codecs::VisibilityResource& pvs) {
    const std::optional<std::vector<const model::Actor*>> placed = instance_actors(doc);
    std::optional<std::unordered_map<u64, u32>> stock = stock_instance_slots(doc);
    const std::optional<std::unordered_map<u64, Trs>> imported = codecs::import_pose_map(doc);
    const u32 stock_rows = pvs.categories[codecs::kStaticInstanceCategory].count;
    if (!placed || !stock || !imported) return std::nullopt;
    std::erase_if(*stock, [&](const auto& row) { return !imported->contains(row.first); });
    // Rows added since import take the slots past the stock ones. A closed-up delete leaves fewer imported rows
    // than the PVS indexes, and their slots no longer name the stock rows, so nothing can be matched.
    if (stock->size() != stock_rows || std::ranges::any_of(*stock, [&](const auto& row) { return row.second >= stock_rows; })) return std::nullopt;
    InstanceMapping out;
    std::unordered_set<u64> seen;
    for (const model::Actor* actor : *placed) {
        const u64 id = static_cast<u64>(actor->nodeid);
        if (!seen.insert(id).second) return std::nullopt;
        const auto it = stock->find(id);
        if (it == stock->end() || it->second >= stock_rows) {
            out.source.emplace_back();
            out.unmapped.push_back(actor->nodeid);
        } else {
            out.source.emplace_back(it->second);
        }
    }
    for (const auto& [actor, slot] : *stock) {
        if (!seen.contains(actor)) out.lost.push_back(slot);
    }
    std::sort(out.lost.begin(), out.lost.end());
    return out;
}

std::unordered_set<u64> occluder_owners(const model::Document& doc) {
    std::unordered_set<u64> out;
    const model::OpaqueBody* body = body_named(doc, codecs::occluder_mesh_cr_emitter().type_name);
    if (body == nullptr) return out;
    if (Result<codecs::OccluderMeshModel> model = codecs::occluder_model_from_body(*body); model.has_value()) {
        for (const codecs::OccluderMeshRow& row : model.value().table.rows) out.insert(row.actor);
    }
    return out;
}

std::vector<ActorNameHash> sorted_actors(const std::unordered_set<u64>& ids) {
    std::vector<ActorNameHash> out;
    out.reserve(ids.size());
    for (u64 id : ids) out.push_back(static_cast<ActorNameHash>(id));
    std::sort(out.begin(), out.end());
    return out;
}

struct EditCtx {
    const model::Document&            doc;
    const codecs::VisibilityResource& pvs;
    const StockFileFetch*             files;
    Facts&                            out;

    void local(VisibilityInput input, std::vector<ActorNameHash> actors, std::vector<VisibilityObject> rows, std::string why,
               bool added = false) {
        out.push_back({input, VisEditScope::Local, std::move(actors), std::move(rows), added, std::move(why)});
    }
    void scoped(VisibilityInput input, VisEditScope scope, std::string why) { out.push_back({input, scope, {}, {}, false, std::move(why)}); }
};

void placements_edits(EditCtx& ctx) {
    const std::optional<std::unordered_map<u64, Trs>> imported = codecs::import_pose_map(ctx.doc);
    if (!imported) {
        ctx.scoped(VisibilityInput::Placements, VisEditScope::OpenEveryCell, "the placements its visibility was baked for are not in the project");
        return;
    }
    std::vector<ActorNameHash> moved, added, deleted;
    std::unordered_set<u64> live;
    for (const model::Actor& actor : ctx.doc.actors) {
        live.insert(static_cast<u64>(actor.nodeid));
        const auto it = imported->find(static_cast<u64>(actor.nodeid));
        if (it == imported->end()) added.push_back(actor.nodeid);
        else if (std::memcmp(&it->second, &actor.transform, sizeof(Trs)) != 0) moved.push_back(actor.nodeid);
    }
    for (const auto& [id, pose] : *imported) {
        if (!live.contains(id)) deleted.push_back(static_cast<ActorNameHash>(id));
    }
    std::sort(deleted.begin(), deleted.end());
    const std::unordered_set<u64> owners = occluder_owners(ctx.doc);
    const auto owns_occluder = [&](const std::vector<ActorNameHash>& ids) {
        return std::ranges::any_of(ids, [&](ActorNameHash id) { return owners.contains(static_cast<u64>(id)); });
    };
    const bool occluder_gone = owns_occluder(moved) || owns_occluder(deleted);
    if (!moved.empty()) ctx.local(VisibilityInput::Placements, std::move(moved), {}, "an object was moved");
    if (!deleted.empty()) ctx.local(VisibilityInput::Placements, std::move(deleted), {}, "an object was deleted");
    if (!added.empty()) ctx.local(VisibilityInput::Placements, std::move(added), {}, "an object was added", true);
    // The bake may have used the occluder to hide what stood behind it (X6).
    if (occluder_gone)
        ctx.scoped(VisibilityInput::Placements, VisEditScope::OpenEveryCell, "an object that blocks sight lines was moved or deleted");
}

void instances_edits(EditCtx& ctx) {
    const std::optional<InstanceMapping> mapping = instance_mapping(ctx.doc, ctx.pvs);
    if (!mapping) {
        ctx.scoped(VisibilityInput::StaticInstances, VisEditScope::OpenEveryCell,
                   "its static instances cannot be matched to the rows its visibility indexes");
        return;
    }
    bool reslotted = false;
    for (u32 s = 0; s < mapping->source.size(); ++s) reslotted |= mapping->source[s] != std::optional<u32>(s);
    if (!mapping->lost.empty()) {
        std::vector<VisibilityObject> rows;
        for (u32 slot : mapping->lost) rows.push_back({codecs::kStaticInstanceCategory, slot});
        ctx.local(VisibilityInput::StaticInstances, {}, std::move(rows), "a static instance lost its row");
    }
    if (!mapping->unmapped.empty()) {
        std::vector<ActorNameHash> actors = mapping->unmapped;
        std::sort(actors.begin(), actors.end());
        ctx.local(VisibilityInput::StaticInstances, std::move(actors), {}, "a static instance was added", true);
    }
    if (reslotted && mapping->lost.empty() && mapping->unmapped.empty())
        ctx.local(VisibilityInput::StaticInstances, {}, {}, "static instances were re-slotted");
}

void geometry_edits(EditCtx& ctx) {
    std::unordered_set<u64> actors = codecs::geometry_changed_actors(ctx.doc);
    for (u64 id : codecs::model_swapped_actors(ctx.doc)) actors.insert(id);
    if (!actors.empty()) ctx.local(VisibilityInput::Geometry, sorted_actors(actors), {}, "an object's geometry was cut or its model swapped");
}

// 5.5a Models: every actor drawing the resource. Static props name their model in the static-instance `asset`
// field; a ModelEdit names its materials; a MaterialEdit binds its textures. A new resource can only reach a
// stock actor through those Document links (any other route edits the actor, which ActorState names). A stock
// material edit reaches every stock model using it, which the Document does not list.
void models_edits(EditCtx& ctx) {
    const model::Document& doc = ctx.doc;
    std::unordered_map<u64, std::vector<u64>> asset_users;
    if (const std::optional<FieldId> asset_field = codecs::record_field_id(codecs::static_instance_system(), "asset")) {
        for (const model::Actor& actor : doc.actors) {
            for (const model::ComponentInstance& c : actor.components) {
                if (c.system != codecs::static_instance_system()) continue;
                for (const auto& [id, value] : c.fields) {
                    if (const auto* asset = id == *asset_field ? std::get_if<Symbol64>(&value.v) : nullptr)
                        asset_users[static_cast<u64>(*asset)].push_back(static_cast<u64>(actor.nodeid));
                }
            }
        }
    }
    std::unordered_map<u64, std::vector<u64>> material_models;   // material -> ModelEdits drawing it
    std::unordered_map<u64, std::vector<const model::Resource*>> texture_materials;
    for (const model::Resource& r : doc.resources) {
        if (const auto* edit = std::get_if<model::ModelEditBody>(&r.body)) {
            for (const auto& [from, to] : edit->materials) material_models[static_cast<u64>(to)].push_back(static_cast<u64>(r.name));
        } else if (const auto* mat = std::get_if<model::MaterialEditBody>(&r.body)) {
            for (const model::TextureBinding& b : mat->textures) texture_materials[static_cast<u64>(b.texture)].push_back(&r);
        }
    }
    std::unordered_set<u64> users;
    const auto add_model_users = [&](u64 model) {
        if (const auto it = asset_users.find(model); it != asset_users.end()) users.insert(it->second.begin(), it->second.end());
    };
    const auto add_material_users = [&](u64 material) {
        if (const auto it = material_models.find(material); it != material_models.end())
            for (u64 m : it->second) add_model_users(m);
    };
    const auto stock_material_edit = [](const model::Resource& r) {
        const auto* mat = std::get_if<model::MaterialEditBody>(&r.body);
        return mat != nullptr && !mat->label.has_value();
    };
    bool differs = false, unresolved = false;
    for (const model::Resource& r : doc.resources) {
        const u64 name = static_cast<u64>(r.name);
        switch (r.kind) {
            case model::ResourceKind::Mesh:
            case model::ResourceKind::ModelEdit: add_model_users(name); break;
            case model::ResourceKind::Material: add_material_users(name); break;
            case model::ResourceKind::MaterialEdit:
                if (stock_material_edit(r)) unresolved = true;
                else add_material_users(name);
                break;
            case model::ResourceKind::Texture:
                if (const auto it = texture_materials.find(static_cast<u64>(r.id)); it != texture_materials.end()) {
                    for (const model::Resource* m : it->second) {
                        if (stock_material_edit(*m)) unresolved = true;
                        else add_material_users(static_cast<u64>(m->name));
                    }
                }
                break;
            default: continue;
        }
        differs = true;
    }
    if (!differs) return;
    ctx.local(VisibilityInput::Models, sorted_actors(users), {}, "it holds imported or edited models, materials or textures");
    if (unresolved)
        ctx.scoped(VisibilityInput::Models, VisEditScope::OpenEveryCell, "a stock material was edited, and the objects drawing it are not listed in the project");
}

void lights_edits(EditCtx& ctx) {
    const Result<codecs::SceneLightTable> lights = codecs::lower_scene_lights(ctx.doc);
    const std::optional<StoredScene> stored = stored_scene(ctx.doc);
    if (!lights.has_value() || !stored) {
        ctx.scoped(VisibilityInput::Lights, VisEditScope::OpenEveryCell, "its lights cannot be read");
        return;
    }
    const std::size_t stored_rows = stored->scene.lights.size();
    if (stored_rows != ctx.pvs.categories[codecs::kLightCategory].count || codecs::lights_changed(lights.value(), stored_rows))
        ctx.local(VisibilityInput::Lights, {}, {}, "a light was added, moved, deleted or reshaped");
}

void volumes_edits(EditCtx& ctx) {
    const std::optional<StoredScene> stored = stored_scene(ctx.doc);
    if (!stored) {
        ctx.scoped(VisibilityInput::Volumes, VisEditScope::OpenEveryCell, "its volumetric lights cannot be read");
        return;
    }
    const std::optional<std::vector<u32>>& source = stored->model.volume_source;
    if (!source) return;
    const u32 stock_rows = ctx.pvs.categories[codecs::kVolumeLightCategory].count;
    bool identity = source->size() == stock_rows;
    for (u32 i = 0; identity && i < stock_rows; ++i) identity = (*source)[i] == i;
    if (!identity) ctx.local(VisibilityInput::Volumes, {}, {}, "a volumetric light was added, deleted or edited");
}

void backdrop_edits(EditCtx& ctx) {
    const model::Document& doc = ctx.doc;
    if (!doc.backdrop_source.level.empty()) {
        ctx.scoped(VisibilityInput::Backdrop, VisEditScope::ForeignWorld, "its backdrop is another map's");
        return;
    }
    if (codecs::stock_world_removed(doc)) {
        ctx.scoped(VisibilityInput::Backdrop, VisEditScope::ForeignWorld, "its world was cleared");
        return;
    }
    const auto mesh_rows = [](auto&& pieces) {
        std::vector<VisibilityObject> rows;
        for (const model::BackdropPiece& p : pieces) rows.push_back({codecs::kMeshCategory, p.mesh_row});
        std::sort(rows.begin(), rows.end(), [](const VisibilityObject& a, const VisibilityObject& b) { return a.index < b.index; });
        rows.erase(std::unique(rows.begin(), rows.end(), [](const VisibilityObject& a, const VisibilityObject& b) { return a.index == b.index; }),
                   rows.end());
        return rows;
    };
    std::vector<model::BackdropPiece> gone = doc.hidden_backdrop;
    gone.insert(gone.end(), doc.deleted_backdrop.begin(), doc.deleted_backdrop.end());
    if (!gone.empty()) ctx.local(VisibilityInput::Backdrop, {}, mesh_rows(gone), "backdrop pieces were hidden or deleted");
    if (!doc.backdrop_materials.empty()) {
        std::vector<model::BackdropPiece> swapped;
        for (const model::BackdropMaterial& m : doc.backdrop_materials) swapped.push_back(m.piece);
        ctx.local(VisibilityInput::Backdrop, {}, mesh_rows(swapped), "backdrop materials were changed");
    }
}

// Collision is not drawn: it only widens where the camera can stand, which the reachable box takes.
void collision_edits(EditCtx& ctx) {
    for (const model::Resource& res : ctx.doc.resources) {
        if (res.kind == model::ResourceKind::CollisionIntent) {
            ctx.local(VisibilityInput::Collision, {}, {}, "it has authored collision");
            return;
        }
    }
}

// The objects of the level whose scripts store other plain values than at import.
std::unordered_set<u64> changed_script_values(const model::Document& doc, const std::unordered_map<u64, u64>& imported,
                                              const std::unordered_map<u64, u64>& level_objects) {
    const std::unordered_map<u64, u64> now = codecs::actor_script_values(doc);
    const auto at = [](const std::unordered_map<u64, u64>& values, u64 id) {
        const auto it = values.find(id);
        return it != values.end() ? it->second : 0;
    };
    std::unordered_set<u64> out;
    for (const model::Actor& actor : doc.actors) {
        const u64 id = static_cast<u64>(actor.nodeid);
        if (level_objects.contains(id) && at(now, id) != at(imported, id)) out.insert(id);
    }
    return out;
}

void script_value_edits(EditCtx& ctx, const std::unordered_set<u64>& changed) {
    if (changed.empty()) return;
    const ScriptReach reach = script_values_change(ctx.doc, changed, ctx.files);
    if (!reach.any_actor.empty()) return ctx.scoped(VisibilityInput::ActorState, VisEditScope::OpenEveryCell, reach.any_actor);
    if (reach.actors.empty()) return ctx.local(VisibilityInput::ActorState, {}, {}, "a script value was changed");
    const std::unordered_set<u64> named(reach.actors.begin(), reach.actors.end());
    ctx.local(VisibilityInput::ActorState, sorted_actors(named), {}, "a value was changed in a script that moves or hides objects");
    const std::unordered_set<u64> occluders = occluder_owners(ctx.doc);
    if (std::ranges::any_of(named, [&](u64 id) { return occluders.contains(id); }))
        ctx.scoped(VisibilityInput::ActorState, VisEditScope::OpenEveryCell, "a changed script value may move or hide an object that blocks sight lines");
}

// Whether a map's copy of a game screen differs only in pictures that stay inside it: such a screen is seen from where the
// game's own is.
bool only_shows_other_pictures(const model::Document& doc, u64 canvas, const StockFileFetch* files) {
    const u64 source = model::canvas_source(doc, canvas);
    const std::span<const model::CanvasFieldEdit> edits = model::canvas_edits_of(doc, canvas);
    if (files == nullptr || source == canvas || edits.empty()) return false;
    for (const model::CanvasFieldEdit& e : edits) {
        if (e.path == "resource" || e.path == "uv") continue;
        const Result<codecs::CanvasElementAdd> add =
            e.path == codecs::kCanvasAddPath ? codecs::decode_element_add(e.value) : Result<codecs::CanvasElementAdd>(std::vector<Diagnostic>{});
        if (!add.has_value() || add.value().kind != static_cast<u32>(codecs::UiPrimType::Sprite)) return false;
    }
    const codecs::CanvasBytesLookup game_canvas = [&](u64 id) -> std::optional<std::vector<u8>> {
        std::vector<u8> bytes;
        if (!(*files)(static_cast<u64>(rad_hash("CUICanvasResourceWin10")), id, bytes)) return std::nullopt;
        return bytes;
    };
    const std::optional<std::vector<u8>> stock = game_canvas(source);
    if (!stock) return false;
    const Result<codecs::CanvasDoc> shown = codecs::apply_canvas_edits_doc(*stock, source, edits, game_canvas);
    if (!shown.has_value()) return false;
    const Result<std::vector<std::array<f32, 4>>> places = codecs::canvas_layout_px(shown.value());
    if (!places.has_value() || places.value().size() != shown.value().elements.size()) return false;
    const f32 width = static_cast<f32>(shown.value().px_w), height = static_cast<f32>(shown.value().px_h);
    for (std::size_t i = 0; i < places.value().size(); ++i) {
        const u64 element = shown.value().elements[i].name_sym;
        if (std::ranges::none_of(edits, [&](const model::CanvasFieldEdit& e) { return e.element == element; })) continue;
        const std::array<f32, 4>& at = places.value()[i];
        if (!(at[0] >= 0.f && at[1] >= 0.f && at[2] <= width && at[3] <= height)) return false;
    }
    return true;
}

// The document without the edits of `edited` objects that change nothing seen: own scripts that act on nothing, and other
// pictures on a screen. Nullopt when there are none. Editing a screen also sets its row's bitmap bit from its flags, as
// the game does on loading; some rows come with the other bit, which `other_bit` gives.
std::optional<model::Document> without_unseen_edits(const EditCtx& ctx, const std::unordered_set<u64>& edited, bool other_bit) {
    std::unordered_set<u64>      still;
    std::unordered_map<u64, u64> screens;   // the map's copy -> the game's screen
    const auto each = [&](auto& doc, auto&& visit) {
        for (auto& actor : doc.actors)
            if (edited.contains(static_cast<u64>(actor.nodeid)))
                for (auto& component : actor.components) visit(component);
    };
    each(ctx.doc, [&](const model::ComponentInstance& c) {
        if (const std::optional<u64> asset = codecs::script_asset_of(c); asset && is_still_script(*asset, ctx.files)) still.insert(*asset);
        for (const auto& [field, value] : c.fields)
            if (const auto* canvas = std::get_if<Symbol64>(&value.v);
                canvas != nullptr && only_shows_other_pictures(ctx.doc, static_cast<u64>(*canvas), ctx.files))
                screens.emplace(static_cast<u64>(*canvas), model::canvas_source(ctx.doc, static_cast<u64>(*canvas)));
    });
    if (still.empty() && screens.empty()) return std::nullopt;
    model::Document out = codecs::actors_without_scripts(ctx.doc, still);
    each(out, [&](model::ComponentInstance& c) {
        bool restored = false;
        for (auto& [field, value] : c.fields) {
            auto* canvas = std::get_if<Symbol64>(&value.v);
            if (canvas == nullptr) continue;
            const auto it = screens.find(static_cast<u64>(*canvas));
            if (it == screens.end()) continue;
            *canvas = static_cast<Symbol64>(it->second);
            restored = true;
        }
        if (!restored || !other_bit) return;
        for (auto& [field, value] : c.fields)
            if (auto* bit = std::get_if<u32>(&value.v); bit != nullptr && field == codecs::bitmap_bit_field()) *bit ^= 1u;
    });
    return out;
}

// An object that a script on another object may move or hide counts as moved: it is drawn from everywhere, and what stood
// behind it is drawn from the cells that saw it.
void own_script_object_edits(EditCtx& ctx) {
    const OwnScriptObjects reached = own_script_objects(ctx.files);
    if (reached.any) return ctx.scoped(VisibilityInput::ActorState, VisEditScope::OpenEveryCell, "a script picks the object it moves or shows while the game runs");
    if (reached.objects.empty()) return;
    const std::unordered_set<u64> occluders = occluder_owners(ctx.doc);
    if (std::ranges::any_of(reached.objects, [&](u64 id) { return occluders.contains(id); }))
        return ctx.scoped(VisibilityInput::ActorState, VisEditScope::OpenEveryCell, "a script may move or hide an object that blocks sight lines");
    ctx.local(VisibilityInput::ActorState, sorted_actors(reached.objects), {}, "a script on another object may move or hide it");
}

// The positive proof: anything the checks above did not explain still names its actor.
void actor_state_edits(EditCtx& ctx) {
    // The draw fingerprints extend the full record: without it the body does not record its objects, whatever else
    // it holds. A draw record for other objects than the full one is not its companion, so every value counts.
    const std::optional<std::unordered_map<u64, u64>> recorded = codecs::import_fingerprint_map(ctx.doc);
    if (!recorded) {
        ctx.scoped(VisibilityInput::ActorState, VisEditScope::OpenEveryCell, "the project does not record its objects as imported");
        return;
    }
    const std::optional<std::unordered_map<u64, u64>> recorded_draw = codecs::import_draw_fingerprint_map(ctx.doc);
    const std::optional<std::unordered_map<u64, u64>> recorded_values = codecs::import_script_value_map(ctx.doc);
    const bool draw_only = recorded_draw && recorded_values && recorded_draw->size() == recorded->size()
                           && std::ranges::all_of(*recorded, [&](const auto& entry) { return recorded_draw->contains(entry.first); });
    const std::unordered_map<u64, u64>* imported = draw_only ? &*recorded_draw : &*recorded;
    std::unordered_set<u64> explained;
    for (const VisEditFact& f : ctx.out)
        for (ActorNameHash a : f.actors) explained.insert(static_cast<u64>(a));
    const auto differing = [&](const std::unordered_map<u64, u64>& now) {
        std::unordered_set<u64> out;
        for (const auto& [nodeid, fingerprint] : now) {
            const auto it = imported->find(nodeid);
            if (it != imported->end() && it->second != fingerprint && !explained.contains(nodeid)) out.insert(nodeid);
        }
        return out;
    };
    std::unordered_set<u64> edited = differing(draw_only ? codecs::actor_draw_fingerprints(ctx.doc) : codecs::actor_fingerprints(ctx.doc));
    std::optional<model::Document> without;
    if (draw_only && !edited.empty()) without = without_unseen_edits(ctx, edited, false);
    if (without) {
        const std::optional<model::Document> other_bit = without_unseen_edits(ctx, edited, true);
        const std::unordered_set<u64>        differing_too = differing(codecs::actor_draw_fingerprints(*other_bit));
        edited = differing(codecs::actor_draw_fingerprints(*without));
        std::erase_if(edited, [&](u64 id) { return !differing_too.contains(id); });
        ctx.local(VisibilityInput::ActorState, {}, {}, "a script that moves and hides nothing, or another picture on a screen");
    }
    if (!edited.empty()) ctx.local(VisibilityInput::ActorState, sorted_actors(edited), {}, "an object's components were edited");
    if (draw_only) script_value_edits(ctx, changed_script_values(without ? *without : ctx.doc, *recorded_values, *recorded));
    own_script_object_edits(ctx);
}

using InputCheck = void (*)(EditCtx&);
constexpr std::array<std::pair<VisibilityInput, InputCheck>, 9> kActionTable{{
    {VisibilityInput::Placements, placements_edits},
    {VisibilityInput::StaticInstances, instances_edits},
    {VisibilityInput::Geometry, geometry_edits},
    {VisibilityInput::Models, models_edits},
    {VisibilityInput::Lights, lights_edits},
    {VisibilityInput::Volumes, volumes_edits},
    {VisibilityInput::Backdrop, backdrop_edits},
    {VisibilityInput::Collision, collision_edits},
    {VisibilityInput::ActorState, actor_state_edits},
}};
// CarriedPvs is checked first, outside the table; every other input must be mapped here.
static_assert(kActionTable.size() + 1 == static_cast<std::size_t>(VisibilityInput::Count));

// Every stock row each actor owned at import, by nodeid, deleted actors included: category 4 through the stored
// +816 rows' word48 (and the live scene node's w48_stock), category 6 through the stock instance table.
std::unordered_map<u64, std::vector<VisibilityObject>> stock_rows_by_actor(const model::Document& doc, const codecs::VisibilityResource& pvs) {
    std::unordered_map<u64, std::vector<VisibilityObject>> out;
    const u32 actor_rows = pvs.categories[codecs::kActorCategory].count;
    const auto add = [&](u64 actor, std::size_t category, u32 index) {
        std::vector<VisibilityObject>& rows = out[actor];
        if (std::ranges::none_of(rows, [&](const VisibilityObject& o) { return o.category == category && o.index == index; }))
            rows.push_back({category, index});
    };
    if (const std::optional<StoredScene> stored = stored_scene(doc)) {
        const std::vector<codecs::SceneTransform>& rows = stored->scene.transforms_816;
        for (std::size_t r = 0; r < rows.size() && r < stored->model.prop_owners.size(); ++r) {
            if (rows[r].word48 >= actor_rows) continue;
            for (u64 owner : stored->model.prop_owners[r]) add(owner, codecs::kActorCategory, rows[r].word48);
        }
    }
    for (const model::Actor& actor : doc.actors) {
        if (actor.scene_node && actor.scene_node->w48_stock && *actor.scene_node->w48_stock < actor_rows)
            add(static_cast<u64>(actor.nodeid), codecs::kActorCategory, *actor.scene_node->w48_stock);
    }
    if (const std::optional<std::unordered_map<u64, u32>> slots = stock_instance_slots(doc)) {
        for (const auto& [actor, slot] : *slots) add(actor, codecs::kStaticInstanceCategory, slot);
    }
    return out;
}

bool row_less(const VisibilityObject& a, const VisibilityObject& b) {
    return a.category != b.category ? a.category < b.category : a.index < b.index;
}
bool row_equal(const VisibilityObject& a, const VisibilityObject& b) { return a.category == b.category && a.index == b.index; }

bool finite(Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

Vec3 rotate(const Quat& q, Vec3 v) {
    const Vec3 u{q.x, q.y, q.z};
    const auto cross = [](Vec3 a, Vec3 b) { return Vec3{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; };
    const Vec3 t = cross(u, v);
    const Vec3 t2{2 * t.x, 2 * t.y, 2 * t.z};
    const Vec3 c = cross(u, t2);
    return {v.x + q.w * t2.x + c.x, v.y + q.w * t2.y + c.y, v.z + q.w * t2.z + c.z};
}

struct BoxGrower {
    Aabb box{{std::numeric_limits<f32>::max(), std::numeric_limits<f32>::max(), std::numeric_limits<f32>::max()},
             {std::numeric_limits<f32>::lowest(), std::numeric_limits<f32>::lowest(), std::numeric_limits<f32>::lowest()}};
    bool any{};
    void point(Vec3 p) {
        if (!finite(p)) return;
        box.lo = {std::min(box.lo.x, p.x), std::min(box.lo.y, p.y), std::min(box.lo.z, p.z)};
        box.hi = {std::max(box.hi.x, p.x), std::max(box.hi.y, p.y), std::max(box.hi.z, p.z)};
        any = true;
    }
    void oriented(Vec3 centre, const Quat& rot, Vec3 half) {
        for (int i = 0; i < 8; ++i) {
            const Vec3 corner{i & 1 ? half.x : -half.x, i & 2 ? half.y : -half.y, i & 4 ? half.z : -half.z};
            const Vec3 r = rotate(rot, corner);
            point({centre.x + r.x, centre.y + r.y, centre.z + r.z});
        }
    }
};

std::unordered_map<u32, Obb> mesh_row_boxes(const model::Document& doc) {
    std::unordered_map<u32, Obb> out;
    const std::optional<StoredScene> stored = stored_scene(doc);
    if (!stored) return out;
    for (const codecs::SceneBoxNode& node : stored->scene.box_tree) {
        if (node.child0 != 0 || !finite(node.bounds.min) || !finite(node.bounds.max)) continue;
        const Vec3 lo = node.bounds.min, hi = node.bounds.max;
        out[node.child1] = Obb{{(lo.x + hi.x) / 2, (lo.y + hi.y) / 2, (lo.z + hi.z) / 2}, {}, {(hi.x - lo.x) / 2, (hi.y - lo.y) / 2, (hi.z - lo.z) / 2}};
    }
    return out;
}

// Row AABBs already hold every vertex; the margin covers float error and draw-time slop such as skinning.
constexpr f32 kDrawnBoundsMargin = 0.5f;
constexpr u64 kUnsetSymbol = 0xFFFFFFFFFFFFFFFFull;
constexpr u64 kMeshListGpuBucket = 0xE642BFB1ABCF76DFull;   // CGMeshListResourceWin10's vertex sidecar

enum class ModelBucket : u8 { Instanced, MeshList };

// A component type that draws a model, and the fields that name it and pose it. A missing asset field leaves
// every row of that type unknown.
struct ModelRowKind {
    CsNameHash             system{};
    std::optional<FieldId> asset;
    std::optional<FieldId> transform;
    ModelBucket            bucket{};
};

std::vector<ModelRowKind> model_row_kinds() {
    struct Spec {
        std::string_view type, asset, transform;
        ModelBucket      bucket;
    };
    constexpr std::array<Spec, 3> kSpecs{{{"CStaticInstanceModelCRWin10", "asset", "transformname", ModelBucket::Instanced},
                                          {"CInstanceModelCRWin10", "asset", "transformname", ModelBucket::Instanced},
                                          {"CModelCRWin10", "init.modelasset", "init.transformname", ModelBucket::MeshList}}};
    std::vector<ModelRowKind> out;
    for (const codecs::CrEmitter& e : codecs::cr_emitters()) {
        for (const Spec& spec : kSpecs) {
            if (e.type_name == spec.type)
                out.push_back({e.system, codecs::record_field_id(e.system, spec.asset), codecs::record_field_id(e.system, spec.transform), spec.bucket});
        }
    }
    return out;
}

const model::FieldValue* field_of(const model::ComponentInstance& c, FieldId id) {
    for (const auto& [field, value] : c.fields) {
        if (field == id) return &value;
    }
    return nullptr;
}

// Model-space AABBs by asset, read once each. Nullopt when the model cannot be read or holds a non-finite bound.
class ModelBoxes {
public:
    ModelBoxes(const model::Document& doc, const StockFileFetch* files) : files_(files) {
        for (const model::Resource& r : doc.resources) {
            const auto* mesh = std::get_if<model::MeshBody>(&r.body);
            if (r.kind == model::ResourceKind::Mesh && mesh != nullptr) document_.emplace(static_cast<u64>(r.name), mesh);
        }
    }

    std::optional<Aabb> local(ModelBucket bucket, u64 asset) {
        std::unordered_map<u64, std::optional<Aabb>>& cache = cache_[static_cast<std::size_t>(bucket)];
        if (const auto it = cache.find(asset); it != cache.end()) return it->second;
        std::optional<Aabb> box = read(bucket, asset);
        cache.emplace(asset, box);
        return box;
    }

private:
    std::optional<Aabb> read(ModelBucket bucket, u64 asset) {
        BoxGrower box;
        const auto take = [&box](Vec3 p) {
            if (!finite(p)) return false;
            box.point(p);
            return true;
        };
        const auto take_row = [&take](const float (&lo)[3], const float (&hi)[3]) {
            return take({lo[0], lo[1], lo[2]}) && take({hi[0], hi[1], hi[2]});
        };
        if (const auto it = document_.find(asset); bucket == ModelBucket::Instanced && it != document_.end()) {
            for (const Vec3& p : it->second->positions)
                if (!take(p)) return std::nullopt;
        } else if (files_ == nullptr) {
            return std::nullopt;
        } else if (bucket == ModelBucket::Instanced) {
            if (!(*files_)(static_cast<u64>(rad_hash("CGInstancedModelResourceWin10")), asset, header_)) return std::nullopt;
            codecs::MeshResourceReader reader;
            std::string error;
            if (!reader.decode_header(header_, error)) return std::nullopt;
            for (const codecs::MeshRow& row : reader.resource().meshes)
                if (!take_row(row.aabb_min, row.aabb_max)) return std::nullopt;
        } else {
            if (!(*files_)(static_cast<u64>(rad_hash("CGMeshListResourceWin10")), asset, header_) || !(*files_)(kMeshListGpuBucket, asset, gpu_))
                return std::nullopt;
            codecs::MeshListReader reader;
            std::string error;
            if (!reader.decode(header_, gpu_, error)) return std::nullopt;
            for (const codecs::MeshListRow& row : reader.resource().meshes)
                if (!take_row(row.aabb_min, row.aabb_max)) return std::nullopt;
        }
        if (!box.any) return std::nullopt;
        return box.box;
    }

    const StockFileFetch*                                       files_;
    std::unordered_map<u64, const model::MeshBody*>             document_;
    std::array<std::unordered_map<u64, std::optional<Aabb>>, 2> cache_;
    std::vector<u8>                                             header_, gpu_;
};

bool moves_at_run_time(const model::Document& doc, const model::Actor& actor) {
    const model::Actor* a = &actor;
    for (std::size_t hops = 0; a != nullptr && hops <= doc.actors.size(); ++hops) {
        if (vis_dynamic_actor(*a)) return true;
        a = a->parent ? model::find_actor(doc, *a->parent) : nullptr;
    }
    return a != nullptr;   // a parent cycle: treat it as moving
}

std::optional<Obb> drawn_bounds(const model::Actor& actor, std::span<const ModelRowKind> kinds, ModelBoxes& boxes) {
    const Trs& t = actor.transform;
    if (!finite(t.pos) || !finite(t.scale)) return std::nullopt;
    BoxGrower local;
    for (const model::ComponentInstance& c : actor.components) {
        for (const ModelRowKind& kind : kinds) {
            if (c.system != kind.system) continue;
            if (!kind.asset) return std::nullopt;
            const model::FieldValue* value = field_of(c, *kind.asset);
            const Symbol64* asset = value != nullptr ? std::get_if<Symbol64>(&value->v) : nullptr;
            if (asset == nullptr) return std::nullopt;
            if (static_cast<u64>(*asset) == kUnsetSymbol) continue;   // names no model, draws nothing
            if (const model::FieldValue* pose = kind.transform ? field_of(c, *kind.transform) : nullptr) {
                const Symbol64* named = std::get_if<Symbol64>(&pose->v);
                const model::ComponentInstance* own = vis_only_transform(actor);
                if (named == nullptr
                    || !codecs::model_follows_object(static_cast<u64>(*named), static_cast<u64>(actor.nodeid), own != nullptr ? static_cast<u64>(own->instance_name) : kUnsetSymbol)) {
                    return std::nullopt;
                }
            }
            const std::optional<Aabb> box = boxes.local(kind.bucket, static_cast<u64>(*asset));
            if (!box) return std::nullopt;
            local.point(box->lo);
            local.point(box->hi);
        }
    }
    if (!local.any) return std::nullopt;
    const Aabb& b = local.box;
    const Vec3 centre{(b.lo.x + b.hi.x) / 2 * t.scale.x, (b.lo.y + b.hi.y) / 2 * t.scale.y, (b.lo.z + b.hi.z) / 2 * t.scale.z};
    const Vec3 half{(b.hi.x - b.lo.x) / 2 * std::fabs(t.scale.x) + kDrawnBoundsMargin,
                    (b.hi.y - b.lo.y) / 2 * std::fabs(t.scale.y) + kDrawnBoundsMargin,
                    (b.hi.z - b.lo.z) / 2 * std::fabs(t.scale.z) + kDrawnBoundsMargin};
    const Vec3 r = rotate(t.rot, centre);
    return Obb{{t.pos.x + r.x, t.pos.y + r.y, t.pos.z + r.z}, t.rot, half};
}

// It only stands there: no component that moves things, spawns players or runs a script.
bool plain_scenery(const model::Actor& actor) {
    static const std::unordered_set<u64> types = [] {
        std::unordered_set<u64> out{static_cast<u64>(codecs::actor_extras_system())};
        for (const std::string_view type :
             {"CTransformCRWin10", "CFrustumCullCRWin10", "COcclusionCullCRWin10", "CBoundingSphereCRWin10", "CLevelAABBCRWin10",
              "CStaticInstanceModelCRWin10", "CInstanceModelCRWin10", "CModelCRWin10", "CR15CollisionCRWin10", "COccluderMeshCRWin10",
              "CTextureStreamingCRWin10"})
            out.insert(static_cast<u64>(codecs::system_of_type(type)));
        out.erase(0);
        return out;
    }();
    return std::ranges::all_of(actor.components, [](const model::ComponentInstance& c) { return types.contains(static_cast<u64>(c.system)); });
}

// Nobody gets to a place they could not reach in the original level: at most, lights were edited and plain scenery was
// added inside the level's own zones, with room to stand on top of it.
bool opens_no_way(const model::Document& doc, std::span<const VisEditFact> facts, const codecs::VisibilityResource& carried, const ActorBounds& bounds) {
    constexpr f32 kStandingRoom = 2.f;
    std::unordered_set<u64> added;
    for (const VisEditFact& f : facts)
        if (f.added)
            for (ActorNameHash a : f.actors) added.insert(static_cast<u64>(a));
    for (const VisEditFact& f : facts) {
        if (f.scope == VisEditScope::Local && (f.input == VisibilityInput::Lights || f.input == VisibilityInput::Volumes)) continue;
        const bool only_added = !f.actors.empty() && std::ranges::all_of(f.actors, [&](ActorNameHash a) { return added.contains(static_cast<u64>(a)); });
        if (f.scope != VisEditScope::Local || !f.rows.empty() || !only_added) return false;
    }
    if (added.empty()) return true;
    for (const model::Actor& actor : doc.actors) {
        if (!added.contains(static_cast<u64>(actor.nodeid))) continue;
        const std::optional<Obb> drawn = bounds ? bounds(actor) : std::nullopt;
        if (!drawn || actor.parent || !plain_scenery(actor)) return false;
        BoxGrower space;
        space.oriented(drawn->pos, drawn->rot,
                       {drawn->half.x - kDrawnBoundsMargin, drawn->half.y - kDrawnBoundsMargin, drawn->half.z - kDrawnBoundsMargin});
        space.box.hi.y += kStandingRoom;
        if (!space.any || !visbuild::box_inside_union(space.box, carried.volumes)) return false;
    }
    return true;
}

template <class T, class U>
Result<T> relayed(const Result<U>& r) {
    const auto d = r.diagnostics();
    return Result<T>(std::vector<Diagnostic>(d.begin(), d.end()));
}

Result<visbuild::BuildInputs> refused(std::string code, std::string message) {
    return Result<visbuild::BuildInputs>(std::vector{Diagnostic{Severity::Blocking, std::move(code), std::move(message), "visibility", {}}});
}

}  // namespace

std::vector<VisEditFact> visibility_edits(const model::Document& doc, const StockFileFetch* files) {
    Facts out;
    const std::optional<codecs::VisibilityResource> pvs = carried_pvs(doc);
    if (!pvs) {
        out.push_back({VisibilityInput::CarriedPvs, VisEditScope::OpenEveryCell, {}, {}, false, "the level's own visibility cannot be read"});
        return out;
    }
    EditCtx ctx{doc, *pvs, files, out};
    for (const auto& [input, check] : kActionTable) check(ctx);
    return out;
}

bool vis_dynamic_actor(const model::Actor& actor) {
    static const std::unordered_set<u64> systems = [] {
        constexpr std::array<std::string_view, 8> kDynamicTypes{"CPhysicsCR", "CR15NetPhysicsCR", "CR15FrisbeeCR", "CR15NetTrackMoverCR",
                                                                "CAnimationCR", "CCharacterAnimationCR", "CR15SyncGrabCR",
                                                                "CR15RigidAttachConstraintCR"};
        std::unordered_set<u64> out;
        for (const codecs::CrEmitter& e : codecs::cr_emitters()) {
            for (std::string_view type : kDynamicTypes) {
                if (e.type_name.starts_with(type) && (e.type_name.size() == type.size() || e.type_name.substr(type.size()) == "Win10"))
                    out.insert(static_cast<u64>(e.system));
            }
        }
        return out;
    }();
    if (model::physics::is_disc(actor)) return true;
    return std::ranges::any_of(actor.components, [](const model::ComponentInstance& c) { return systems.contains(static_cast<u64>(c.system)); });
}

const model::ComponentInstance* vis_only_transform(const model::Actor& actor) {
    static const CsNameHash system = codecs::system_of_type("CTransformCRWin10");
    const model::ComponentInstance* only = nullptr;
    for (const model::ComponentInstance& c : actor.components) {
        if (c.system != system) continue;
        if (only != nullptr) return nullptr;
        only = &c;
    }
    return only;
}

VisRemap vis_remap(const model::Document& doc, std::span<const VisEditFact> facts, const codecs::VisibilityResource& carried) {
    VisRemap out;
    const std::unordered_map<u64, std::vector<VisibilityObject>> stock_rows = stock_rows_by_actor(doc, carried);
    bool lights = false, volumes = false;
    for (const VisEditFact& f : facts) {
        out.remap.open_every_cell |= f.scope == VisEditScope::OpenEveryCell;
        out.foreign_world |= f.scope == VisEditScope::ForeignWorld;
        lights |= f.input == VisibilityInput::Lights;
        volumes |= f.input == VisibilityInput::Volumes;
        for (ActorNameHash a : f.actors) (f.added ? out.added_actors : out.named_actors).insert(static_cast<u64>(a));
        if (std::ranges::find(g_faults.not_vacated, f.input) != g_faults.not_vacated.end()) continue;
        out.remap.vacated.insert(out.remap.vacated.end(), f.rows.begin(), f.rows.end());
        if (f.added) continue;
        for (ActorNameHash a : f.actors) {
            if (const auto it = stock_rows.find(static_cast<u64>(a)); it != stock_rows.end())
                out.remap.vacated.insert(out.remap.vacated.end(), it->second.begin(), it->second.end());
        }
    }
    std::sort(out.remap.vacated.begin(), out.remap.vacated.end(), row_less);
    out.remap.vacated.erase(std::unique(out.remap.vacated.begin(), out.remap.vacated.end(), row_equal), out.remap.vacated.end());

    if (std::optional<InstanceMapping> mapping = instance_mapping(doc, carried)) {
        out.remap.instance_source = std::move(mapping->source);
    } else {
        // Unmatched instances read 1 from every cell; the StaticInstances fact has already opened every cell.
        const std::optional<std::vector<const model::Actor*>> placed = instance_actors(doc);
        out.remap.instance_source.assign(placed ? placed->size() : carried.categories[codecs::kStaticInstanceCategory].count, std::nullopt);
    }
    if (lights) {
        if (Result<codecs::SceneLightTable> table = codecs::lower_scene_lights(doc); table.has_value())
            out.remap.light_source = std::move(table.value().light_source);
    }
    if (volumes) {
        if (const std::optional<StoredScene> stored = stored_scene(doc); stored && stored->model.volume_source) {
            for (u32 s : *stored->model.volume_source)
                out.remap.volume_source.push_back(s == codecs::kNoVolumeSource ? std::nullopt : std::optional<u32>(s));
        }
    }
    return out;
}

bool vis_zones_edited(const model::VisZoneModel& zones) { return !zones.stock.empty() || !zones.user.empty() || !zones.sees.empty(); }

Result<visbuild::BuildInputs> gather_build_inputs(const model::Document& doc, const codecs::VisibilityResource* carried,
                                                  const codecs::ExportedCounts& counts, const ActorBounds& bounds, const VisScenery* scenery) {
    return gather_build_inputs(doc, carried, counts, visibility_edits(doc), bounds, scenery);
}

Result<visbuild::BuildInputs> gather_build_inputs(const model::Document& doc, const codecs::VisibilityResource* carried,
                                                  const codecs::ExportedCounts& counts, std::span<const VisEditFact> facts,
                                                  const ActorBounds& bounds, const VisScenery* scenery) {
    // VZ9: with no carried PVS (a from-scratch level) every row is Added and the zones and rules alone decide.
    if (carried != nullptr && std::ranges::any_of(facts, [](const VisEditFact& f) { return f.input == VisibilityInput::CarriedPvs; }))
        return refused("VIS.GATHER.CARRIED_UNREADABLE", "the level's own visibility cannot be read");
    VisRemap vr = carried != nullptr ? vis_remap(doc, facts, *carried) : VisRemap{};

    visbuild::BuildInputs in;
    in.stock = carried;
    in.counts = counts;
    in.foreign_world = vr.foreign_world;
    in.reach_as_stock = carried != nullptr && opens_no_way(doc, facts, *carried, bounds);
    // An object drawn from anywhere, or a zone set to see another, needs a region that every place sees.
    in.regions_as_stock = facts.empty() && doc.vis_rules.empty()
                          && std::ranges::none_of(doc.vis_zones.sees, [](const model::VisSeesOverride& s) { return s.state == model::VisSees::See; });
    in.zones = &doc.vis_zones;
    in.rules = doc.vis_rules;
    in.automatic = doc.vis_zones.automatic.value_or(false) && scenery != nullptr && !scenery->walls.empty();
    if (in.automatic) in.walls = scenery->walls;
    const bool proof_off = vr.foreign_world || vr.remap.open_every_cell;
    std::unordered_set<u64> vacated_rows;
    for (const VisibilityObject& o : vr.remap.vacated) vacated_rows.insert(u64{o.category} << 32 | o.index);
    const auto vacated = [&](std::size_t category, u32 index) { return vacated_rows.contains(u64{category} << 32 | index); };

    BoxGrower reach;
    for (const model::Actor& actor : doc.actors) reach.point(actor.transform.pos);
    if (carried != nullptr)
        for (const codecs::VisibilityBox& v : carried->volumes) reach.oriented(v.centre, v.rotation, v.half);
    const std::unordered_map<u32, Obb> mesh_boxes = vr.foreign_world ? std::unordered_map<u32, Obb>{} : mesh_row_boxes(doc);
    for (const auto& [row, box] : mesh_boxes) reach.oriented(box.pos, box.rot, box.half);
    for (const model::Resource& r : doc.resources) {
        const auto* collision = std::get_if<model::CollisionIntentBody>(&r.body);
        if (collision == nullptr) continue;
        for (const model::Resource& m : doc.resources) {
            if (m.id != collision->source_mesh) continue;
            if (const auto* mesh = std::get_if<model::MeshBody>(&m.body))
                for (const Vec3& p : mesh->positions) reach.point(p);
        }
    }
    BoxGrower roam = reach;
    for (const model::VisStockZoneEdit& z : doc.vis_zones.stock)
        if (z.box) reach.oriented(z.box->pos, z.box->rot, z.box->half);
    for (const model::VisUserZone& z : doc.vis_zones.user) reach.oriented(z.box.pos, z.box.rot, z.box.half);
    const auto at_least_a_metre = [](BoxGrower& g) {
        if (!g.any) g.point({0, 0, 0});
        for (f32 Vec3::* axis : {&Vec3::x, &Vec3::y, &Vec3::z}) {
            const f32 short_by = 1.f - (g.box.hi.*axis - g.box.lo.*axis);
            if (short_by > 0) {
                g.box.lo.*axis -= short_by / 2;
                g.box.hi.*axis += short_by / 2;
            }
        }
        return g.box;
    };
    in.reachable = at_least_a_metre(reach);
    in.roam = at_least_a_metre(roam);
    const Vec3 span{in.reachable.hi.x - in.reachable.lo.x, in.reachable.hi.y - in.reachable.lo.y, in.reachable.hi.z - in.reachable.lo.z};
    const Vec3 middle{(in.reachable.lo.x + in.reachable.hi.x) / 2, (in.reachable.lo.y + in.reachable.hi.y) / 2,
                      (in.reachable.lo.z + in.reachable.hi.z) / 2};

    const auto actor_object = [&](const model::Actor& actor, std::size_t category, u32 index, std::optional<u32> stock_index) {
        visbuild::BuildObject o;
        o.category = static_cast<u8>(category);
        o.index = index;
        o.actor = actor.nodeid;
        o.dynamic = vis_dynamic_actor(actor);
        const u64 id = static_cast<u64>(actor.nodeid);
        std::optional<Obb> drawn = bounds ? bounds(actor) : std::nullopt;
        if (drawn && finite(drawn->pos) && finite(drawn->half)) {
            o.bounds = *drawn;
            o.bounds_margin = kDrawnBoundsMargin;
            o.still = scenery != nullptr && scenery->still.contains(id);
        } else if (finite(actor.transform.pos)) {
            o.bounds = Obb{actor.transform.pos, {}, span};   // spans the reachable box from anywhere inside it
        } else {
            o.bounds = Obb{middle, {}, span};
            o.open = true;
        }
        if (!stock_index || carried == nullptr || vr.added_actors.contains(id)) {
            o.origin = visbuild::ObjectOrigin::Added;
        } else if (proof_off || vr.named_actors.contains(id) || vacated(category, *stock_index)) {
            o.origin = visbuild::ObjectOrigin::Named;
        } else {
            o.origin = visbuild::ObjectOrigin::Stock;
            o.stock_index = stock_index;
        }
        in.objects.push_back(o);
    };

    Result<std::vector<ActorId>> order = codecs::scene_block_order(doc);
    if (!order.has_value()) return relayed<visbuild::BuildInputs>(order);
    Result<codecs::Word48Plan> plan = codecs::plan_word48(doc, order.value(), codecs::stock_category4_count(doc));
    if (!plan.has_value()) return relayed<visbuild::BuildInputs>(plan);
    for (std::size_t i = 0; i < order.value().size() && i < plan.value().value.size(); ++i) {
        const u32 word48 = plan.value().value[i];
        const model::Actor* actor = model::find_actor(doc, order.value()[i]);
        if (word48 == codecs::kNoWord48 || actor == nullptr) continue;
        actor_object(*actor, codecs::kActorCategory, word48, actor->scene_node ? actor->scene_node->w48_stock : std::nullopt);
    }

    if (const std::optional<std::vector<const model::Actor*>> placed = instance_actors(doc)) {
        for (u32 s = 0; s < placed->size(); ++s) {
            const std::optional<u32> source = s < vr.remap.instance_source.size() ? vr.remap.instance_source[s] : std::nullopt;
            actor_object(*(*placed)[s], codecs::kStaticInstanceCategory, s, source);
        }
    } else {
        const u32 instances = carried != nullptr ? carried->categories[codecs::kStaticInstanceCategory].count : counts.static_instances.value_or(0);
        for (u32 s = 0; s < instances; ++s) {
            visbuild::BuildObject o;
            o.category = static_cast<u8>(codecs::kStaticInstanceCategory);
            o.index = s;
            o.bounds = Obb{middle, {}, span};
            o.origin = visbuild::ObjectOrigin::Named;
            o.open = true;
            in.objects.push_back(o);
        }
    }

    const u32 mesh_rows = counts.mesh_rows.value_or(carried != nullptr ? carried->categories[codecs::kMeshCategory].count : 0);
    for (u32 r = 0; r < mesh_rows; ++r) {
        visbuild::BuildObject o;
        o.category = static_cast<u8>(codecs::kMeshCategory);
        o.index = r;
        if (const auto it = mesh_boxes.find(r); it != mesh_boxes.end()) {
            o.bounds = it->second;
        } else {
            o.bounds = Obb{middle, {}, span};
            o.open = true;
        }
        if (carried == nullptr) {
            o.origin = visbuild::ObjectOrigin::Added;
        } else if (proof_off || vacated(codecs::kMeshCategory, r)) {
            o.origin = visbuild::ObjectOrigin::Named;
        } else {
            o.origin = visbuild::ObjectOrigin::Stock;
            o.stock_index = r;
        }
        in.objects.push_back(o);
    }

    std::sort(in.objects.begin(), in.objects.end(), [](const visbuild::BuildObject& a, const visbuild::BuildObject& b) {
        if (a.category != b.category) return a.category < b.category;
        if (a.index != b.index) return a.index < b.index;
        return a.actor < b.actor;
    });
    in.remap = std::move(vr.remap);
    return in;
}

Result<codecs::ExportedCounts> vis_exported_counts(const model::Document& doc) {
    Result<std::vector<ActorId>> order = codecs::scene_block_order(doc);
    if (!order.has_value()) return relayed<codecs::ExportedCounts>(order);
    Result<codecs::Word48Plan> plan = codecs::plan_word48(doc, order.value(), codecs::stock_category4_count(doc));
    if (!plan.has_value()) return relayed<codecs::ExportedCounts>(plan);
    codecs::ExportedCounts counts;
    counts.actors = plan.value().category4_count;
    if (const Result<codecs::SceneLightTable> lights = codecs::lower_scene_lights(doc); lights.has_value())
        counts.light_rows = static_cast<u32>(lights.value().lights.size());
    if (const auto placed = instance_actors(doc)) counts.static_instances = static_cast<u32>(placed->size());
    if (const std::optional<StoredScene> stored = stored_scene(doc)) counts.volume_rows = static_cast<u32>(stored->scene.volumes_56.size());
    if (!doc.backdrop_source.level.empty()) counts.mesh_rows = doc.backdrop_source.mesh_rows;
    return counts;
}

ActorBounds vis_actor_bounds(const model::Document& doc, const StockFileFetch* files) {
    const std::vector<ModelRowKind> kinds = model_row_kinds();
    ModelBoxes boxes(doc, files);
    auto drawn = std::make_shared<std::unordered_map<const model::Actor*, Obb>>();
    for (const model::Actor& actor : doc.actors) {
        if (moves_at_run_time(doc, actor)) continue;
        if (std::optional<Obb> b = drawn_bounds(actor, kinds, boxes)) drawn->emplace(&actor, *b);
    }
    return [drawn](const model::Actor& actor) -> std::optional<Obb> {
        const auto it = drawn->find(&actor);
        if (it == drawn->end()) return std::nullopt;
        return it->second;
    };
}

std::optional<codecs::VisibilityResource> vis_carried_pvs(const model::Document& doc) { return carried_pvs(doc); }

bool vis_hides_drawn_zone(const model::VisZoneModel& zones) {
    return std::ranges::any_of(zones.sees, [](const model::VisSeesOverride& s) {
        return s.state == model::VisSees::Hide && (s.to & model::kVisStockZoneBit) == 0;
    });
}

Result<GatheredInputs> gather_build_inputs(const model::Document& doc, const ActorBounds& bounds, const VisScenery* scenery, const StockFileFetch* files) {
    std::optional<codecs::VisibilityResource> pvs = carried_pvs(doc);
    const auto pvs_name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(codecs::visibility_emitter().type_name)));
    const bool blank = std::ranges::none_of(doc.resources, [&](const model::Resource& r) {
        return r.kind == model::ResourceKind::Opaque && r.name == pvs_name;
    });
    if (!pvs && !blank) return Result<GatheredInputs>(std::vector{Diagnostic{Severity::Blocking, "VIS.GATHER.CARRIED_UNREADABLE",
                                                                   "the level's own visibility cannot be read", "visibility", {}}});
    GatheredInputs out;
    if (pvs) out.carried = std::make_shared<const codecs::VisibilityResource>(std::move(*pvs));
    Result<codecs::ExportedCounts> counts = vis_exported_counts(doc);
    if (!counts.has_value()) return relayed<GatheredInputs>(counts);
    Result<visbuild::BuildInputs> in = gather_build_inputs(doc, out.carried.get(), counts.value(), visibility_edits(doc, files), bounds, scenery);
    if (!in.has_value()) return relayed<GatheredInputs>(in);
    out.inputs = std::move(in.value());
    return out;
}

void set_gather_faults(const GatherFaults& faults) { g_faults = faults; }

}  // namespace echo

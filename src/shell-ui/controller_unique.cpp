// Make unique (MATERIALS_SPLITTER §6.3, §6.11): the selected static props get their own copy of their model and of
// every material it draws, so a later edit reaches them alone. One undo entry.
#include <algorithm>
#include <cstdio>
#include <map>
#include <unordered_map>
#include <unordered_set>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/level_table_patches.hpp>
#include <echo/codecs/mesh_resource.hpp>
#include <echo/codecs/mesh_surgery.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/document-model/physics.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/persistence/minted_name.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/persistence/derived_marks.hpp>
#include <echo/document-model/duplicate_resource.hpp>
#include <echo/renderer/mesh_scene.hpp>
#include <ui/controller.hpp>
#include <ui/object_names.hpp>

namespace echo::ui {
namespace detail {
// stock_copy.cpp: appends the derived_from mark the copy (copy_kind, copy) of (source_kind, source) carries, if any.
Status copy_mark(const EditorController&, model::ResourceKind source_kind, u64 source, model::ResourceKind copy_kind, u64 copy,
                 std::vector<model::DerivedMark>& marks);
extern bool g_copy_mutant_refuse_unnamed;   // stock_copy.cpp
bool g_copy_mutant_movables_kept = false;   // must-fail (fw_materials movables-kept): the copy rule re-points static props only
}  // namespace detail

namespace {

const std::string kUniqueLabel = "Make unique";
const std::string kChangeLabel = "Change material";   // its copies are a step of the change the user made

Status unique_status(Severity severity, std::string code, std::string message) {
    Status status;
    status.add({severity, std::move(code), std::move(message), {}, {}});
    return status;
}


bool signed_less(u64 a, u64 b) { return static_cast<i64>(a) < static_cast<i64>(b); }

bool runs_script(const model::Actor& actor) {
    static const CsNameHash script = codecs::system_of_type("CScriptCRWin10");
    return std::ranges::any_of(actor.components, [](const model::ComponentInstance& c) { return c.system == script; });
}

// "Red paint" -> "Red paint 2", the first number no material holds.
std::string next_label(const model::Document& doc, const std::string& label) {
    std::unordered_set<std::string> taken;
    for (const model::Resource& r : doc.resources) {
        if (const auto* own = std::get_if<model::MaterialBody>(&r.body); own != nullptr && own->label) taken.insert(*own->label);
        if (const auto* edit = std::get_if<model::MaterialEditBody>(&r.body); edit != nullptr && edit->label) taken.insert(*edit->label);
    }
    const std::string base(numbered_name(label).base);
    for (u32 n = 2;; ++n) {
        std::string next = base + " " + std::to_string(n);
        if (!taken.contains(next)) return next;
    }
}

struct Placement {
    const model::Actor*             actor{};
    const model::ComponentInstance* component{};
    FieldId                         field{};
    const model::FieldValue*        asset{};
    u64                             model{};
    bool                            movable{};
};

std::optional<Placement> placement_of(const model::Actor& actor, FieldId asset_field) {
    for (const model::ComponentInstance& comp : actor.components) {
        if (comp.system != codecs::static_instance_system()) continue;
        for (const auto& [id, value] : comp.fields) {
            if (const auto* model = id == asset_field ? std::get_if<Symbol64>(&value.v) : nullptr) {
                return Placement{&actor, &comp, asset_field, &value, static_cast<u64>(*model)};
            }
        }
    }
    return std::nullopt;
}

// The fields a game model is placed by: a static prop's `asset` and a movable's CInstanceModelCR `asset` (FWR-185).
struct DrawFields {
    FieldId                static_asset{};
    CsNameHash             movable_system{};
    std::optional<FieldId> movable_asset;
};

std::optional<DrawFields> draw_fields() {
    const std::optional<FieldId> static_asset = codecs::record_field_id(codecs::static_instance_system(), "asset");
    if (!static_asset) return std::nullopt;
    const CsNameHash movable_system = codecs::system_of_type("CInstanceModelCRWin10");
    return DrawFields{*static_asset, movable_system, codecs::record_field_id(movable_system, "asset")};
}

// Every model the object places, static row and movable rows alike: the props a copy-rule re-point must reach.
std::vector<Placement> placements_of(const model::Actor& actor, const DrawFields& fields) {
    std::vector<Placement> out;
    for (const model::ComponentInstance& comp : actor.components) {
        const bool movable = fields.movable_asset && comp.system == fields.movable_system;
        if (!movable && comp.system != codecs::static_instance_system()) continue;
        const FieldId field = movable ? *fields.movable_asset : fields.static_asset;
        for (const auto& [id, value] : comp.fields) {
            if (const auto* model = id == field ? std::get_if<Symbol64>(&value.v) : nullptr) {
                out.push_back({&actor, &comp, field, &value, static_cast<u64>(*model), movable});
                break;
            }
        }
    }
    return out;
}

// The Document's resources by name, per kind make-unique reads, and who draws each material.
struct Resources {
    std::unordered_map<u64, const model::Resource*> model_edits, meshes, material_edits, materials;
    std::unordered_map<u32, const model::Resource*> by_id;
    std::unordered_set<u64>                         names;
    std::unordered_map<u64, u32>                    material_users;   // material name -> Document models drawing it

    explicit Resources(const model::Document& doc) {
        for (const model::Resource& r : doc.resources) {
            const u64 name = static_cast<u64>(r.name);
            names.insert(name);
            by_id.emplace(static_cast<u32>(r.id), &r);
            switch (r.kind) {
                case model::ResourceKind::ModelEdit:    model_edits.emplace(name, &r); break;
                case model::ResourceKind::Mesh:         meshes.emplace(name, &r); break;
                case model::ResourceKind::MaterialEdit: material_edits.emplace(name, &r); break;
                case model::ResourceKind::Material:     materials.emplace(name, &r); break;
                default: break;
            }
        }
        for (const auto& [name, r] : model_edits) {
            std::unordered_set<u64> drawn;
            for (const auto& [from, to] : std::get<model::ModelEditBody>(r->body).materials) drawn.insert(static_cast<u64>(to));
            for (const u64 m : drawn) ++material_users[m];
        }
        for (const auto& [name, r] : meshes) {
            const auto* mesh = std::get_if<model::MeshBody>(&r->body);
            if (mesh == nullptr) continue;
            std::unordered_set<u64> drawn;
            for (const model::MeshSubmesh& s : mesh->submeshes)
                if (const auto m = by_id.find(static_cast<u32>(s.material)); m != by_id.end()) drawn.insert(static_cast<u64>(m->second->name));
            for (const u64 m : drawn) ++material_users[m];
        }
    }

    // A material only one Document model draws and that is no stock material's everywhere edit: a copy that
    // model already owns. A stock-keyed edit or conversion also reaches every stock model drawing the key.
    bool owned(u64 material) const {
        const auto users = material_users.find(material);
        if (users == material_users.end() || users->second != 1) return false;
        if (const auto e = material_edits.find(material); e != material_edits.end())
            return static_cast<u64>(std::get<model::MaterialEditBody>(e->second->body).base) != material;
        if (const auto m = materials.find(material); m != materials.end()) {
            const auto* body = std::get_if<model::MaterialBody>(&m->second->body);
            return body != nullptr && body->converted_from.value_or(Symbol64{}) != Symbol64{material};
        }
        return false;
    }
};

// A prop's asset field, captured by value: the steps that add the copies run before the field is written.
struct Repoint {
    ActorId           actor{};
    ActorNameHash     nodeid{};
    CsNameHash        system{};
    Symbol64          instance{};
    FieldId           field{};
    model::FieldValue before;
    u64               next{};
};

struct NewResource {
    model::ResourceKind kind{};
    u64                 name{};
    model::ModelFragment body;
    model::ResourceKind source_kind{};   // what the copy was made from, for its derived_from mark
    u64                 source{};
};

// A map-scoped name for a copy of `root`, filed under "derived/<what>/" and not in `taken`; nullopt with no map name.
std::optional<u64> mint_derived(const std::string& map, std::string_view what, u64 root, std::unordered_set<u64>& taken) {
    for (u32 n = 0;; ++n) {
        Result<keys::MapScopedKey> key = keys::map_scoped(map, "derived/" + std::string(what) + "/", foundation::HexKey(root), "/" + std::to_string(n));
        if (!key.has_value()) return std::nullopt;
        if (taken.insert(static_cast<u64>(key.value().hash)).second) return static_cast<u64>(key.value().hash);
    }
}

}  // namespace

// The engine finds a placed model through its row's index into the table's model list, which SResource::Finalize
// keeps sorted and deduplicated: re-pointed rows re-derive the list and every index that moves.
Status EditorController::repool_static_instances(CommandId key) {
    const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(codecs::static_instance_system());
    if (emitter == nullptr || codecs::pooled_indices(*emitter).empty()) return {};
    const auto state_name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(emitter->type_name)));
    const model::Resource* state = nullptr;
    for (const model::Resource& r : document().resources)
        if (r.kind == model::ResourceKind::Opaque && r.name == state_name) state = &r;
    const auto* body = state != nullptr ? std::get_if<model::OpaqueBody>(&state->body) : nullptr;
    if (body == nullptr) return unique_status(Severity::Blocking, "MAT.UNIQUE.NO_TABLE", "This level carries no state for its static props, so they can't be made unique. Open a game level, or a map made from one.");

    struct Row {
        const model::Actor*             actor;
        const model::ComponentInstance* comp;
        codecs::RowFields               fields;
    };
    std::vector<Row> rows;
    for (const model::Actor& a : document().actors)
        for (const model::ComponentInstance& comp : a.components)
            if (comp.system == codecs::static_instance_system()) rows.push_back({&a, &comp, comp.fields});
    std::vector<codecs::RowFields*> fields;
    for (Row& row : rows) fields.push_back(&row.fields);
    Result<model::OpaqueBody> pooled = codecs::repool(*emitter, *body, fields);
    if (!pooled.has_value()) return Status(std::vector<Diagnostic>(pooled.diagnostics().begin(), pooled.diagnostics().end()));

    const std::vector<codecs::PooledIndex> pooled_fields = codecs::pooled_indices(*emitter);
    std::vector<persist::AuthoredCommand> moved;
    for (const Row& row : rows) {
        for (std::size_t f = 0; f < row.fields.size(); ++f) {
            if (std::ranges::none_of(pooled_fields, [&](const codecs::PooledIndex& p) { return p.index == row.fields[f].first; })) continue;
            const model::FieldValue& before = row.comp->fields[f].second;
            const model::FieldValue& after = row.fields[f].second;
            const u32* was = std::get_if<u32>(&before.v);
            const u32* now = std::get_if<u32>(&after.v);
            if (was != nullptr && now != nullptr && *was == *now) continue;
            Result<persist::AuthoredCommand> set = persist::author_set_field(row.actor->id, row.actor->nodeid, row.comp->system, row.comp->instance_name,
                                                                             row.fields[f].first, after, before, kUniqueLabel);
            if (!set.has_value()) return apply_authored(std::move(set), "make unique");
            moved.push_back(std::move(set.value()));
        }
    }
    if (Status s = apply_grouped(persist::author_set_resource_body(state->id, state->name, std::move(pooled.value()), *body, kUniqueLabel), key,
                                 kUniqueLabel, "make unique");
        !s.ok())
        return s;
    if (moved.empty()) return {};
    return apply_grouped(persist::author_compound(std::move(moved), kUniqueLabel), key, kUniqueLabel, "make unique");
}

Status EditorController::make_props_unique(std::span<const ActorId> ids) { return make_props_unique(ids, CommandId{}); }

Status EditorController::make_props_unique(std::span<const ActorId> ids, CommandId shared_key, const std::string& step_name) {
    const bool copy_named = !step_name.empty();
    if (!session_.is_open()) return unique_status(Severity::Blocking, "UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const std::optional<DrawFields> asset_fields = draw_fields();
    if (!asset_fields) return unique_status(Severity::Blocking, "MAT.UNIQUE.LAYOUT", "This editor cannot read which model a prop draws.");
    check_material_cache();
    const model::Document& doc = document();
    const Resources resources(doc);
    // An import's physics body and its scripts never name its mesh, so a movable one can draw a copy too.
    const auto import_of = [&](const model::Actor& actor) -> std::optional<Placement> {
        for (const Placement& placement : placements_of(actor, *asset_fields))
            if (resources.meshes.contains(placement.model)) return placement;
        return std::nullopt;
    };

    // The selection's props, grouped by the model they draw, in first-selected order.
    std::vector<u64> model_order;
    std::unordered_map<u64, std::vector<Placement>> groups;
    std::unordered_set<u32> seen;
    std::size_t props = 0;
    for (const ActorId id : ids) {
        if (!seen.insert(static_cast<u32>(id)).second) continue;
        const model::Actor* actor = model::find_actor(doc, id);
        if (actor == nullptr) continue;
        std::optional<Placement> placement = import_of(*actor);
        if (!placement && !model::physics::components(*actor).empty()) {
            return unique_status(Severity::Blocking, "MAT.UNIQUE.PHYSICS",
                                 shown_object_name(*actor) + " is a physics object; its model is shared with its physics body, so it can't have a copy of its own.");
        }
        if (!placement && runs_script(*actor)) {
            return unique_status(Severity::Blocking, "MAT.UNIQUE.SCRIPTED",
                                 shown_object_name(*actor) + " runs a script that may switch its model, so it can't have a copy of its own.");
        }
        if (!placement) placement = placement_of(*actor, asset_fields->static_asset);
        if (!placement) {
            return unique_status(Severity::Blocking, "UI.MATERIAL.NOT_A_PROP",
                                 shown_object_name(*actor) + " is not a static prop, so it has no model to copy.");
        }
        auto [group, added] = groups.try_emplace(placement->model);
        if (added) model_order.push_back(placement->model);
        group->second.push_back(*placement);
        ++props;
    }
    if (groups.empty()) return unique_status(Severity::Blocking, "UI.MATERIAL.NOT_A_PROP", "Select the static props to make unique.");

    std::unordered_map<u64, u32> model_users;
    for (const model::Actor& a : doc.actors) {
        std::unordered_set<u64> drawn;
        for (const Placement& p : placements_of(a, *asset_fields))
            if (drawn.insert(p.model).second) ++model_users[p.model];
    }

    std::unordered_set<u64> taken = resources.names;
    const std::string scope = session_.map_name().empty() ? session_.settings().level_name : session_.map_name();
    const std::string map = scope.empty() ? edit_map_name(true) : scope;
    std::string mint_error;
    const auto mint = [&](std::string_view what, u64 root) { return mint_derived(map, what, root, taken); };
    const auto no_name = [] {
        return unique_status(Severity::Blocking, "MAT.UNIQUE.NAME", "This map has no name to file the copies under. Name the map first.");
    };

    // One copy per material, shared by the whole selection. A copy binds copies of its Document maps too: an
    // edit to the source material (a new tint, a reset) drops the maps it bound, and must not take the copy's.
    std::vector<NewResource> new_materials;
    std::unordered_map<u64, u64> material_copy;
    std::vector<std::pair<ResourceId, u64>> texture_copies;
    std::unordered_map<u32, u64> texture_copy;
    std::optional<Status> failure;
    const auto copy_texture = [&](ResourceId texture) {
        if (texture_copy.contains(static_cast<u32>(texture))) return;
        const auto source = resources.by_id.find(static_cast<u32>(texture));
        if (source == resources.by_id.end()) return;
        const std::optional<u64> name = mint("texture", static_cast<u64>(source->second->name));
        if (!name) {
            failure = no_name();
            return;
        }
        texture_copy.emplace(static_cast<u32>(texture), *name);
        texture_copies.emplace_back(texture, *name);
    };
    const auto copy_material = [&](u64 material) -> u64 {
        if (const auto hit = material_copy.find(material); hit != material_copy.end()) return hit->second;
        // A custom material (F11) is already the project's own map-scoped material: Make unique keeps drawing it, so
        // its label is neither duplicated nor split from its edits. An edit of the selection alone needs its own.
        if (const auto e = resources.material_edits.find(material); !copy_named &&
            e != resources.material_edits.end() && std::get<model::MaterialEditBody>(e->second->body).label
            && material_api_mutant() != MaterialApiMutant::CopyCustomOnUnique) {
            return material;
        }
        NewResource copy;
        copy.source_kind = model::ResourceKind::Material;
        copy.source = material;
        u64 root = material;
        if (const auto e = resources.material_edits.find(material); e != resources.material_edits.end()) {
            copy.kind = model::ResourceKind::MaterialEdit;
            copy.source_kind = model::ResourceKind::MaterialEdit;
            copy.body = e->second->body;
            root = static_cast<u64>(std::get<model::MaterialEditBody>(e->second->body).base);
            for (const model::TextureBinding& b : std::get<model::MaterialEditBody>(e->second->body).textures) copy_texture(b.texture);
        } else if (const auto m = resources.materials.find(material); m != resources.materials.end()) {
            copy.kind = model::ResourceKind::Material;
            copy.body = m->second->body;
            if (const auto* body = std::get_if<model::MaterialBody>(&m->second->body)) {
                root = static_cast<u64>(body->converted_from.value_or(Symbol64{material}));
                for (const model::TextureBinding& b : body->bindings) copy_texture(b.texture);
            }
        } else {
            const std::shared_ptr<const std::vector<u8>> bytes = stock_material(material);
            const Result<model::Sha256> sha = bytes ? persist::sha256(*bytes) : Result<model::Sha256>(std::vector<Diagnostic>{});
            if (!sha.has_value()) {
                failure = unique_status(Severity::Blocking, "MAT.STOCK.MISSING",
                                        "Material " + foundation::id_name(material, foundation::IdKind::Material) + " is not in the game files this editor reads, so it can't be copied.");
                return 0;
            }
            model::MaterialEditBody edit;
            edit.base = Symbol64{material};
            edit.base_sha = sha.value();
            copy.kind = model::ResourceKind::MaterialEdit;
            copy.body = std::move(edit);
        }
        const std::optional<u64> name = mint("material", root);
        if (!name) {
            failure = no_name();
            return 0;
        }
        if (copy_named) {
            if (auto* own = std::get_if<model::MaterialBody>(&copy.body); own != nullptr && own->label) own->label = next_label(doc, *own->label);
            if (auto* edit = std::get_if<model::MaterialEditBody>(&copy.body); edit != nullptr && edit->label) edit->label = next_label(doc, *edit->label);
        }
        copy.name = *name;
        material_copy.emplace(material, *name);
        new_materials.push_back(std::move(copy));
        return *name;
    };
    // A model the selection wholly uses keeps the copies it already owns; any other gets copies of all.
    const auto material_for = [&](u64 material, bool keep_owned) {
        return keep_owned && resources.owned(material) ? material : copy_material(material);
    };

    struct RootModel {
        render::MeshBlobs     blobs;
        std::array<u8, 32>    sha{};
        std::vector<u64>      material_names;
    };
    std::unordered_map<u64, RootModel> roots;
    const auto root_model = [&](u64 key) -> const RootModel* {
        if (const auto hit = roots.find(key); hit != roots.end()) return &hit->second;
        RootModel root;
        codecs::MeshResourceReader reader;
        std::string error;
        if (!corpus_models().fetch(Symbol64{key}, root.blobs) || !reader.decode(root.blobs.header, root.blobs.gpu, error)) {
            failure = unique_status(Severity::Blocking, "MODEL.ROOT.MISSING",
                                    "Model " + foundation::id_name(key, foundation::IdKind::Model) + " is not in the game files this editor reads, so it can't be copied.");
            return nullptr;
        }
        std::vector<u8> bytes = root.blobs.header;
        bytes.insert(bytes.end(), root.blobs.gpu.begin(), root.blobs.gpu.end());
        const Result<model::Sha256> sha = persist::sha256(bytes);
        if (!sha.has_value()) {
            failure = unique_status(Severity::Blocking, "MODEL.ROOT.MISSING", "Model " + foundation::id_name(key, foundation::IdKind::Model) + " could not be read.");
            return nullptr;
        }
        root.sha = sha.value();
        root.material_names = reader.resource().material_names;
        std::sort(root.material_names.begin(), root.material_names.end());
        root.material_names.erase(std::unique(root.material_names.begin(), root.material_names.end()), root.material_names.end());
        return &roots.emplace(key, std::move(root)).first->second;
    };

    // What each group's props will draw. Import meshes are rebuilt once their material copies have ids.
    struct ImportPlan {
        u64                  mesh{};       // the source mesh's name
        u64                  next{};       // the mesh the props will draw: `mesh` when changed in place
        std::map<u32, u64>   materials;    // source material id -> the material name drawn instead
    };
    std::vector<NewResource>             new_models;
    std::vector<persist::ResourceChange> in_place;
    std::vector<ImportPlan>              imports;
    std::vector<codecs::ModelCopy>       copies;
    std::vector<Repoint>                 repoint;
    for (const u64 model : model_order) {
        const std::vector<Placement>& placements = groups.at(model);
        const bool covers_all = model_users[model] == placements.size();
        u64 drawn = model;

        if (const auto mesh_it = resources.meshes.find(model); mesh_it != resources.meshes.end()) {
            const auto* mesh = std::get_if<model::MeshBody>(&mesh_it->second->body);
            if (mesh == nullptr) return unique_status(Severity::Blocking, "MAT.UNIQUE.MODEL", "This prop's model cannot be copied.");
            ImportPlan plan{model, model, {}};
            bool changes = !covers_all;
            for (const model::MeshSubmesh& s : mesh->submeshes) {
                const auto m = resources.by_id.find(static_cast<u32>(s.material));
                if (m == resources.by_id.end() || plan.materials.contains(static_cast<u32>(s.material))) continue;
                const u64 name = static_cast<u64>(m->second->name);
                const u64 next = material_for(name, covers_all);
                if (failure) return *failure;
                changes |= next != name;
                plan.materials.emplace(static_cast<u32>(s.material), next);
            }
            if (!changes) continue;
            if (!covers_all) {
                const auto split_root = mesh->split_root ? resources.by_id.find(static_cast<u32>(*mesh->split_root)) : resources.by_id.end();
                const std::optional<u64> name = mint("model", split_root != resources.by_id.end() ? static_cast<u64>(split_root->second->name) : model);
                if (!name) return no_name();
                plan.next = drawn = *name;
                copies.push_back({drawn, model});   // a movable's too: its material is read and exported by the row its mesh has
            }
            imports.push_back(std::move(plan));
        } else {
            const auto edit_it = resources.model_edits.find(model);
            const auto* derived = edit_it != resources.model_edits.end() ? &std::get<model::ModelEditBody>(edit_it->second->body) : nullptr;
            const u64 root_key = derived != nullptr ? static_cast<u64>(derived->base) : model;
            const RootModel* root = root_model(root_key);
            if (root == nullptr) return *failure;
            if (derived != nullptr && derived->base_sha != root->sha) {
                return unique_status(Severity::Blocking, "MODEL.STALE_BASE",
                                     "The model this prop's copy was made from has changed since, so it can't be copied again.");
            }
            model::ModelEditBody next = derived != nullptr ? *derived : model::ModelEditBody{Symbol64{model}, root->sha, {}, {}, {}};
            const bool keep_owned = derived != nullptr && covers_all;
            next.materials.clear();
            for (const u64 name : root->material_names) {
                u64 current = name;
                if (derived != nullptr) {
                    for (const auto& [from, to] : derived->materials)
                        if (static_cast<u64>(from) == name) current = static_cast<u64>(to);
                }
                const u64 replacement = material_for(current, keep_owned);
                if (failure) return *failure;
                next.materials.emplace_back(Symbol64{name}, Symbol64{replacement});
            }
            std::ranges::sort(next.materials, [](const auto& a, const auto& b) { return signed_less(static_cast<u64>(a.first), static_cast<u64>(b.first)); });
            if (keep_owned && next.materials == derived->materials) continue;
            if (!keep_owned) {
                const std::optional<u64> name = mint("model", root_key);
                if (!name) return no_name();
                drawn = *name;
                copies.push_back({drawn, model});
            }
            Result<codecs::DerivedModel> check = codecs::derive_model(next, root->blobs.header, root->blobs.gpu, drawn);
            if (!check.has_value()) {
                Status refused;
                for (const Diagnostic& d : check.diagnostics()) refused.add(d);
                return refused;
            }
            if (keep_owned) in_place.push_back({edit_it->second->id, model::ModelFragment{std::move(next)}});
            else new_models.push_back({model::ResourceKind::ModelEdit, drawn, model::ModelFragment{std::move(next)}});
        }
        if (drawn != model)
            for (const Placement& p : placements)
                repoint.push_back({p.actor->id, p.actor->nodeid, p.component->system, p.component->instance_name, p.field, *p.asset, drawn});
    }
    if (new_materials.empty() && new_models.empty() && in_place.empty() && imports.empty()) {
        return unique_status(Severity::Info, "MAT.UNIQUE.ALREADY", "The selected props already have their own model and materials.");
    }

    Result<std::optional<model::BodyPatch>> rows = codecs::copied_model_rows(doc, copies);
    if (!rows.has_value()) {
        Status refused;
        for (const Diagnostic& d : rows.diagnostics()) refused.add(d);
        return refused;
    }

    const CommandId key = shared_key != CommandId{} ? shared_key : CommandId{0x4000'0000'0000'0000ull | ++paste_serial_};
    const std::size_t depth = session_.commands().undo_depth();
    const auto take_back = [&](Status failed) {
        if (session_.commands().undo_depth() != depth) session_.commands().undo();
        publish_changes();
        return failed;
    };
    const auto step = [&](Result<persist::AuthoredCommand> authored) { return apply_grouped(std::move(authored), key, copy_named ? step_name : kUniqueLabel, "make unique"); };

    std::vector<model::DerivedMark> marks;
    for (const auto& [texture, name] : texture_copies) {
        const model::Resource* source = model::find_resource(document(), texture);
        if (Status s = detail::copy_mark(*this, model::ResourceKind::Texture, static_cast<u64>(source->name), model::ResourceKind::Texture, name, marks);
            !s.ok())
            return take_back(s);
        if (Status s = step(persist::author_resource_add(document(), model::ResourceKind::Texture, static_cast<ResourceNameHash>(name), source->body,
                                                         kUniqueLabel));
            !s.ok())
            return take_back(s);
    }
    if (!texture_copies.empty()) {
        std::unordered_map<u64, ResourceId> texture_ids;
        for (const model::Resource& r : document().resources)
            if (r.kind == model::ResourceKind::Texture) texture_ids.emplace(static_cast<u64>(r.name), r.id);
        const auto rebind = [&](std::vector<model::TextureBinding>& bindings) {
            for (model::TextureBinding& b : bindings)
                if (const auto copy = texture_copy.find(static_cast<u32>(b.texture)); copy != texture_copy.end()) b.texture = texture_ids.at(copy->second);
        };
        for (NewResource& r : new_materials) {
            if (auto* edit = std::get_if<model::MaterialEditBody>(&r.body)) rebind(edit->textures);
            else if (auto* body = std::get_if<model::MaterialBody>(&r.body)) rebind(body->bindings);
        }
    }
    for (NewResource& r : new_materials) {
        if (Status s = detail::copy_mark(*this, r.source_kind, r.source, r.kind, r.name, marks); !s.ok()) return take_back(s);
        if (Status s = step(persist::author_resource_add(document(), r.kind, static_cast<ResourceNameHash>(r.name), std::move(r.body), kUniqueLabel)); !s.ok())
            return take_back(s);
    }
    if (!marks.empty()) {
        if (Status s = step(Result<persist::AuthoredCommand>(persist::author_derived_marks(document(), marks, kUniqueLabel))); !s.ok()) return take_back(s);
    }
    for (NewResource& r : new_models) {
        if (Status s = step(persist::author_resource_add(document(), r.kind, static_cast<ResourceNameHash>(r.name), std::move(r.body), kUniqueLabel)); !s.ok())
            return take_back(s);
    }
    // Imported meshes draw materials by id, which the copies only have now.
    const Resources added(document());
    for (const ImportPlan& plan : imports) {
        const model::Resource* source = added.meshes.at(plan.mesh);
        model::MeshBody body = std::get<model::MeshBody>(source->body);
        for (model::MeshSubmesh& s : body.submeshes) {
            const auto next = plan.materials.find(static_cast<u32>(s.material));
            if (next == plan.materials.end()) continue;
            const auto copy = added.materials.find(next->second);
            const auto copy_edit = added.material_edits.find(next->second);
            if (copy != added.materials.end()) s.material = copy->second->id;
            else if (copy_edit != added.material_edits.end()) s.material = copy_edit->second->id;
        }
        if (plan.next == plan.mesh) {
            in_place.push_back({source->id, model::ModelFragment{std::move(body)}});
            continue;
        }
        if (!body.split_root) body.split_root = source->id;
        if (Status s = step(persist::author_resource_add(document(), model::ResourceKind::Mesh, static_cast<ResourceNameHash>(plan.next),
                                                         model::ModelFragment{std::move(body)}, kUniqueLabel));
            !s.ok())
            return take_back(s);
    }
    if (!in_place.empty()) {
        if (Status s = step(persist::author_resource_set(document(), in_place, kUniqueLabel)); !s.ok()) return take_back(s);
    }
    if (rows.value()) {
        const model::BodyPatch& patch = *rows.value();
        const model::Resource* table = nullptr;
        for (const model::Resource& r : document().resources)
            if (r.kind == patch.kind && r.name == patch.name) table = &r;
        if (table == nullptr) return take_back(unique_status(Severity::Blocking, "MAT.UNIQUE.NO_TABLE", "This level has no static-prop table, so its props can't be made unique. Open a game level, or a map made from one."));
        if (Status s = step(persist::author_set_resource_body(table->id, table->name, patch.after, patch.before, kUniqueLabel)); !s.ok())
            return take_back(s);
    }
    if (!repoint.empty()) {
        std::vector<persist::AuthoredCommand> fields;
        for (const Repoint& r : repoint) {
            model::FieldValue value = r.before;
            value.v = Symbol64{r.next};
            Result<persist::AuthoredCommand> set =
                persist::author_set_field(r.actor, r.nodeid, r.system, r.instance, r.field, std::move(value), r.before, kUniqueLabel);
            if (!set.has_value()) return take_back(apply_authored(std::move(set), "make unique"));
            fields.push_back(std::move(set.value()));
        }
        if (Status s = step(persist::author_compound(std::move(fields), kUniqueLabel)); !s.ok()) return take_back(s);
        if (Status s = repool_static_instances(key); !s.ok()) return take_back(s);
    }
    // A shape's copy is a shape of its own, so its size and steps stay editable. An undo leaves the record without a mesh,
    // as undoing the shape itself does.
    for (const ImportPlan& plan : imports) {
        if (plan.next == plan.mesh) continue;
        const auto record = std::ranges::find_if(import_sources_, [&](const ImportSource& s) { return s.origin.blockout && std::ranges::find(s.meshes, plan.mesh) != s.meshes.end(); });
        if (record == import_sources_.end()) continue;
        std::unordered_map<u64, u64> copy_of;
        for (const auto& [id, copy] : plan.materials) {
            if (const model::Resource* m = model::find_resource(document(), static_cast<ResourceId>(id))) copy_of.emplace(static_cast<u64>(m->name), copy);
        }
        const auto follow = [&](u64& material) {
            if (const auto copy = copy_of.find(material); copy != copy_of.end()) material = copy->second;
        };
        ImportSource own = *record;
        own.meshes = {plan.next};
        for (auto& [material, file_name] : own.materials) follow(material);
        for (std::vector<u64>& part : own.slots) std::ranges::for_each(part, follow);
        for (u32 n = 2; std::ranges::find(import_sources_, own.name, &ImportSource::name) != import_sources_.end(); ++n) own.name = record->name + "_" + std::to_string(n);
        import_sources_.push_back(std::move(own));
    }
    Status done;
    done.add({Severity::Info, "MAT.UNIQUE.DONE",
              std::to_string(props) + " props now have their own model and materials; changing them changes no other prop.", {}, {}});
    return done;
}

// A physics or scripted prop can't be given a model copy yet (BACKLOG-0.2.2), so a game material one of them draws
// through a game model is refused before anything is written, naming every such prop.
Status EditorController::stock_draw_refusal(u64 material) {
    const std::optional<DrawFields> asset_fields = draw_fields();
    if (!asset_fields) return unique_status(Severity::Blocking, "MAT.UNIQUE.LAYOUT", "This editor cannot read which model a prop draws.");
    check_material_cache();
    const model::Document& doc = document();
    const Resources resources(doc);

    std::unordered_map<u64, bool> model_draws;   // game model -> it draws `material`
    const auto draws_material = [&](u64 model) {
        auto [draws, added] = model_draws.try_emplace(model, false);
        if (added) {
            const std::vector<u64> drawn = materials_drawn(model);
            draws->second = std::ranges::find(drawn, material) != drawn.end();
        }
        return draws->second;
    };
    std::vector<std::string> physics, scripted;
    for (const model::Actor& a : doc.actors) {
        const bool is_physics = !model::physics::components(a).empty();
        if (!is_physics && !runs_script(a)) continue;
        const bool draws = std::ranges::any_of(placements_of(a, *asset_fields), [&](const Placement& p) {
            return !resources.meshes.contains(p.model) && !resources.model_edits.contains(p.model) && draws_material(p.model);
        });
        if (!draws) continue;
        // Stock props mostly ship unnamed, so the message quotes what the Hierarchy shows.
        const auto renamed = labels_.find(static_cast<u64>(a.nodeid));
        (is_physics ? physics : scripted).push_back(renamed != labels_.end() ? renamed->second : actor_label(a, session_.names()));
    }
    if (physics.empty() && scripted.empty()) return {};

    const auto listed = [](const std::vector<std::string>& names) {
        if (detail::g_copy_mutant_refuse_unnamed) return std::string("some props");
        std::string out;
        for (std::size_t i = 0; i < names.size(); ++i) out += (i == 0 ? "" : i + 1 == names.size() ? " and " : ", ") + names[i];
        return out;
    };
    Status refused;
    if (!physics.empty()) {
        refused.add({Severity::Blocking, "MAT.UNIQUE.PHYSICS",
                     "This game material is used by " + std::string(physics.size() == 1 ? "a physics prop, which" : "physics props, which")
                         + " can't be re-pointed to the map's own copy yet because a physics prop's model is shared with its physics body: "
                         + listed(physics) + ". The material was not changed.",
                     {}, {}});
    }
    if (!scripted.empty()) {
        refused.add({Severity::Blocking, "MAT.UNIQUE.SCRIPTED",
                     "This game material is used by " + std::string(scripted.size() == 1 ? "a scripted prop, which" : "scripted props, which")
                         + " can't be re-pointed to the map's own copy yet because a script may switch a prop's model: " + listed(scripted)
                         + ". The material was not changed.",
                     {}, {}});
    }
    return refused;
}

// Objects coloured one by one often end alike. Each selected object whose own model draws the same as another's takes that
// one, so equal looks stay one model and one material in the exported map.
Status EditorController::share_equal_looks(std::span<const ActorId> ids, CommandId key) {
    const std::optional<DrawFields> fields = draw_fields();
    if (!fields) return {};
    const model::Document& doc = document();
    const Resources        resources(doc);
    const auto             own_model = [&](u64 name) -> const model::Resource* {
        if (const auto mesh = resources.meshes.find(name); mesh != resources.meshes.end()) return mesh->second;
        const auto edit = resources.model_edits.find(name);
        return edit != resources.model_edits.end() ? edit->second : nullptr;
    };
    const auto root_of = [](const model::Resource& r) -> u64 {
        if (const auto* edit = std::get_if<model::ModelEditBody>(&r.body)) return static_cast<u64>(edit->base);
        const auto* mesh = std::get_if<model::MeshBody>(&r.body);
        return static_cast<u64>(mesh != nullptr && mesh->split_root ? *mesh->split_root : r.id);
    };
    // Per model and way of drawing it: a static prop needs a row of the static table, which a model only movables draw lacks.
    std::vector<std::pair<const model::Resource*, bool>> placed;
    std::unordered_set<u64>                              seen[2];
    for (const model::Actor& actor : doc.actors)
        for (const Placement& p : placements_of(actor, *fields))
            if (const model::Resource* r = own_model(p.model); r != nullptr && seen[p.movable].insert(p.model).second) placed.emplace_back(r, p.movable);

    std::vector<persist::AuthoredCommand>                     moves;
    std::map<std::pair<u64, bool>, const model::Resource*>    taken;
    for (const ActorId id : ids) {
        const model::Actor* actor = model::find_actor(doc, id);
        if (actor == nullptr) continue;
        for (const Placement& p : placements_of(*actor, *fields)) {
            const model::Resource* own = own_model(p.model);
            if (own == nullptr) continue;
            const auto [hit, fresh] = taken.try_emplace({p.model, p.movable}, own);
            if (fresh) {
                for (const auto& [other, movable] : placed) {
                    if (other == own) break;   // the first of the alike ones is the one all take
                    if (movable != p.movable || other->kind != own->kind || root_of(*other) != root_of(*own) || !model::draws_alike(doc, *other, *own)) continue;
                    hit->second = other;
                    break;
                }
            }
            if (hit->second == own) continue;
            model::FieldValue value = *p.asset;
            value.v = Symbol64{static_cast<u64>(hit->second->name)};
            Result<persist::AuthoredCommand> set = persist::author_set_field(actor->id, actor->nodeid, p.component->system, p.component->instance_name,
                                                                             p.field, std::move(value), *p.asset, kUniqueLabel);
            if (!set.has_value()) return Status(std::vector<Diagnostic>(set.diagnostics().begin(), set.diagnostics().end()));
            moves.push_back(std::move(set.value()));
        }
    }
    if (moves.empty()) return {};
    if (Status s = apply_grouped(persist::author_compound(std::move(moves), kChangeLabel), key, kChangeLabel, "share equal looks"); !s.ok()) return s;
    return repool_static_instances(key);
}

// A game model names its materials in its own file, so its props, static and movable, reach `to` through one model
// copy per model that remaps only `from`; a model copy the map already owns is remapped in place. Imports draw by id
// and need nothing. The caller has run stock_draw_refusal(from): make_own_copy runs it once, before anything is written.
Status EditorController::repoint_stock_draws(u64 from, u64 to, CommandId key, const std::string& label) {
    const std::optional<DrawFields> asset_fields = draw_fields();
    if (!asset_fields) return unique_status(Severity::Blocking, "MAT.UNIQUE.LAYOUT", "This editor cannot read which model a prop draws.");
    check_material_cache();
    const model::Document& doc = document();
    const Resources resources(doc);

    std::vector<u64> model_order;
    std::unordered_map<u64, std::vector<Placement>> groups;
    std::unordered_set<u64> statically_placed;   // a movable binds its own file's rows, so only these get a table row
    for (const model::Actor& a : doc.actors) {
        for (const Placement& placement : placements_of(a, *asset_fields)) {
            if (resources.meshes.contains(placement.model) || (placement.movable && detail::g_copy_mutant_movables_kept)) continue;
            auto [group, added] = groups.try_emplace(placement.model);
            if (added) model_order.push_back(placement.model);
            group->second.push_back(placement);
            if (!placement.movable) statically_placed.insert(placement.model);
        }
    }

    const std::string scope = session_.map_name().empty() ? session_.settings().level_name : session_.map_name();
    const std::string map = scope.empty() ? edit_map_name(true) : scope;
    std::unordered_set<u64> taken = resources.names;
    std::vector<persist::ResourceChange> in_place;
    std::vector<NewResource>             new_models;
    std::vector<codecs::ModelCopy>       copies;
    std::vector<Repoint>                 repoint;
    for (const u64 model : model_order) {
        // The draw lists stay cached for the level, so only a model no read has drawn yet is fetched and decoded.
        // Only a model that draws `from` is fetched again below for its SHA-256 and derive_model check.
        const std::vector<u64> drawn = materials_drawn(model);
        if (std::ranges::find(drawn, from) == drawn.end()) continue;
        const auto remapped = [&](model::ModelEditBody body) {
            body.materials.emplace_back(Symbol64{from}, Symbol64{to});
            std::ranges::sort(body.materials, [](const auto& a, const auto& b) { return signed_less(static_cast<u64>(a.first), static_cast<u64>(b.first)); });
            return body;
        };
        if (const auto edit_it = resources.model_edits.find(model); edit_it != resources.model_edits.end()) {
            in_place.push_back({edit_it->second->id, model::ModelFragment{remapped(std::get<model::ModelEditBody>(edit_it->second->body))}});
            continue;
        }
        render::MeshBlobs blobs;
        if (!corpus_models().fetch(Symbol64{model}, blobs)) {
            return unique_status(Severity::Blocking, "MODEL.ROOT.MISSING",
                                 "Model " + foundation::id_name(model, foundation::IdKind::Model) + " is not in the game files this editor reads, so its props can't draw the map's own copy.");
        }
        std::vector<u8> bytes = blobs.header;
        bytes.insert(bytes.end(), blobs.gpu.begin(), blobs.gpu.end());
        const Result<model::Sha256> sha = persist::sha256(bytes);
        if (!sha.has_value()) return Status(std::vector<Diagnostic>(sha.diagnostics().begin(), sha.diagnostics().end()));
        const std::optional<u64> name = mint_derived(map, "model", model, taken);
        if (!name) return unique_status(Severity::Blocking, "MAT.UNIQUE.NAME", "This map has no name to file its model copies under. Name the map first.");
        model::ModelEditBody next = remapped(model::ModelEditBody{Symbol64{model}, sha.value(), {}, {}, {}, {}});
        if (Result<codecs::DerivedModel> check = codecs::derive_model(next, blobs.header, blobs.gpu, *name); !check.has_value())
            return Status(std::vector<Diagnostic>(check.diagnostics().begin(), check.diagnostics().end()));
        new_models.push_back({model::ResourceKind::ModelEdit, *name, model::ModelFragment{std::move(next)}});
        if (statically_placed.contains(model)) copies.push_back({*name, model});
        for (const Placement& p : groups.at(model))
            repoint.push_back({p.actor->id, p.actor->nodeid, p.component->system, p.component->instance_name, p.field, *p.asset, *name});
    }

    Result<std::optional<model::BodyPatch>> rows = codecs::copied_model_rows(doc, copies);
    if (!rows.has_value()) return Status(std::vector<Diagnostic>(rows.diagnostics().begin(), rows.diagnostics().end()));
    const auto step = [&](Result<persist::AuthoredCommand> authored) { return apply_grouped(std::move(authored), key, label, "material copy"); };
    for (NewResource& r : new_models) {
        if (Status s = step(persist::author_resource_add(document(), r.kind, static_cast<ResourceNameHash>(r.name), std::move(r.body), label)); !s.ok())
            return s;
    }
    if (!in_place.empty()) {
        if (Status s = step(persist::author_resource_set(document(), in_place, label)); !s.ok()) return s;
    }
    if (rows.value()) {
        const model::BodyPatch& patch = *rows.value();
        const auto table = std::ranges::find_if(document().resources, [&](const model::Resource& r) { return r.kind == patch.kind && r.name == patch.name; });
        if (table == document().resources.end()) return unique_status(Severity::Blocking, "MAT.UNIQUE.NO_TABLE", "This level has no static-prop table, so its props can't draw the map's own copy.");
        if (Status s = step(persist::author_set_resource_body(table->id, table->name, patch.after, patch.before, label)); !s.ok()) return s;
    }
    if (repoint.empty()) return {};
    std::vector<persist::AuthoredCommand> fields;
    for (const Repoint& r : repoint) {
        model::FieldValue value = r.before;
        value.v = Symbol64{r.next};
        Result<persist::AuthoredCommand> set = persist::author_set_field(r.actor, r.nodeid, r.system, r.instance, r.field, std::move(value), r.before, label);
        if (!set.has_value()) return Status(std::vector<Diagnostic>(set.diagnostics().begin(), set.diagnostics().end()));
        fields.push_back(std::move(set.value()));
    }
    if (Status s = step(persist::author_compound(std::move(fields), label)); !s.ok()) return s;
    return repool_static_instances(key);
}

}  // namespace echo::ui

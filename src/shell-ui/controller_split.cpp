// The splitter's commands (MATERIALS_SPLITTER §6.10-§6.12, packet S3): Split off and Delete faces on one prop or
// on every prop sharing its root model, as one undo entry, and the Inspector's collision shape for a split part.
#include <algorithm>
#include <cstdio>
#include <unordered_map>
#include <unordered_set>

#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/level_table_patches.hpp>
#include <echo/codecs/mesh_resource.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/document-model/physics.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/persistence/minted_name.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/renderer/mesh_scene.hpp>
#include <ui/controller.hpp>
#include <ui/object_names.hpp>

namespace echo::ui {
namespace {

Status split_status(Severity severity, std::string code, std::string message) {
    Status status;
    status.add({severity, std::move(code), std::move(message), {}, {}});
    return status;
}

Status from(std::span<const Diagnostic> diagnostics) {
    Status status;
    for (const Diagnostic& d : diagnostics) status.add(d);
    return status;
}


bool runs_script(const model::Actor& actor) {
    static const CsNameHash script = codecs::system_of_type("CScriptCRWin10");
    return std::ranges::any_of(actor.components, [](const model::ComponentInstance& c) { return c.system == script; });
}

struct Placement {
    ActorId           actor{};
    ActorNameHash     nodeid{};
    CsNameHash        system{};
    Symbol64          instance{};
    model::FieldValue asset;
    u64               model{};
};

std::optional<Placement> placement_of(const model::Actor& actor, FieldId asset_field) {
    for (const model::ComponentInstance& comp : actor.components) {
        if (comp.system != codecs::static_instance_system()) continue;
        for (const auto& [id, value] : comp.fields) {
            if (const auto* model = id == asset_field ? std::get_if<Symbol64>(&value.v) : nullptr) {
                return Placement{actor.id, actor.nodeid, comp.system, comp.instance_name, value, static_cast<u64>(*model)};
            }
        }
    }
    return std::nullopt;
}

const model::Resource* resource_named(const model::Document& doc, model::ResourceKind kind, u64 name) {
    for (const model::Resource& r : doc.resources)
        if (r.kind == kind && static_cast<u64>(r.name) == name) return &r;
    return nullptr;
}

const model::Resource* opaque(const model::Document& doc, std::string_view type_name) {
    return resource_named(doc, model::ResourceKind::Opaque, static_cast<u64>(rad_hash(type_name)));
}

const model::OpaqueBody* opaque_body(const model::Document& doc, std::string_view type_name) {
    const model::Resource* r = opaque(doc, type_name);
    return r != nullptr ? std::get_if<model::OpaqueBody>(&r->body) : nullptr;
}

// The root a model is made from: a stock model is its own, a ModelEdit names its base, an import mesh its
// split_root (or itself).
u64 root_of(const model::Document& doc, u64 model) {
    if (const model::Resource* edit = resource_named(doc, model::ResourceKind::ModelEdit, model))
        return static_cast<u64>(std::get<model::ModelEditBody>(edit->body).base);
    if (const model::Resource* mesh = resource_named(doc, model::ResourceKind::Mesh, model)) {
        const auto* body = std::get_if<model::MeshBody>(&mesh->body);
        if (body != nullptr && body->split_root) {
            if (const model::Resource* root = model::find_resource(doc, *body->split_root)) return static_cast<u64>(root->name);
        }
    }
    return model;
}

std::string refused_line(std::size_t physics, std::size_t scripted, std::size_t stale) {
    std::string line;
    const auto part = [&](std::size_t n, const char* why) {
        if (n == 0) return;
        if (!line.empty()) line += "; ";
        line += std::to_string(n) + (n == 1 ? " prop skipped: " : " props skipped: ") + why;
    };
    part(physics, "physics props can't be split");
    part(scripted, "scripted props can't be split");
    part(stale, "their model copy was made from game files that have changed since");
    return line;
}

// The lowest-nodeid stock owner of `root`'s collision: what every copy of the root collides as (§6.6).
std::optional<codecs::CarriedCollision> root_soup(const codecs::BvhModel& bvh, const model::OpaqueBody* materials, u64 root) {
    for (const codecs::CollisionOwner& owner : bvh.owners) {
        if (owner.asset != root) continue;
        if (std::optional<codecs::CarriedCollision> soup = codecs::collision_of_prop(bvh, materials, owner.nodeid)) return soup;
    }
    return std::nullopt;
}

}  // namespace

struct EditorController::PendingSplit {
    struct Group {
        std::vector<Placement> props;
        std::optional<ResourceId> in_place;   // the group's own model, changed in place
        model::ResourceKind kind{};
        std::vector<std::string> piece_names;
    };
    SplitRequest                     request;
    std::vector<Group>               groups;
    // What the job read: a delta on any of them while it runs makes its result stale.
    std::unordered_set<u32>          read_resources, read_actors;
    bool                             stale{};
    std::string                      skipped;
    std::unique_ptr<SplitJob>        job;
    std::vector<SplitGroup>          job_groups;   // the keys the job was given, parallel to `groups`
};

u32 EditorController::split_copies(ActorId id) const {
    const std::optional<FieldId> asset_field = codecs::record_field_id(codecs::static_instance_system(), "asset");
    const model::Actor* actor = model::find_actor(document(), id);
    const std::optional<Placement> placement = actor && asset_field ? placement_of(*actor, *asset_field) : std::nullopt;
    if (!placement) return 0;
    const model::Document& doc = document();
    const u64 root = root_of(doc, placement->model);
    u32 copies = 0;
    for (const model::Actor& a : doc.actors)
        if (const std::optional<Placement> p = placement_of(a, *asset_field); p && root_of(doc, p->model) == root) ++copies;
    return copies;
}

Status EditorController::start_split(SplitRequest request) {
    pending_split_.reset();
    publish_changes();   // edits made before the split are not changes made while its job runs
    if (!split_watching_) {
        split_watching_ = true;
        subscribe([this](std::span<const SceneDelta> deltas) {
            PendingSplit* pending = pending_split_.get();
            if (pending == nullptr) return;
            for (const SceneDelta& d : deltas) {
                // A slot shift names no actor but rewrites slot words of any actor past it: conservatively stale.
                pending->stale = pending->stale || d.kind == DeltaKind::Reset
                                 || (d.kind == DeltaKind::SlotsShifted && !pending->read_actors.empty())
                                 || (d.kind == DeltaKind::ResourceChanged && pending->read_resources.contains(static_cast<u32>(d.resource)))
                                 || (d.kind != DeltaKind::ResourceChanged && pending->read_actors.contains(static_cast<u32>(d.actor)));
            }
        });
    }
    if (!session_.is_open()) return split_status(Severity::Blocking, "UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const std::optional<FieldId> asset_field = codecs::record_field_id(codecs::static_instance_system(), "asset");
    if (!asset_field) return split_status(Severity::Blocking, "UI.SPLIT.LAYOUT", "This editor cannot read which model a prop draws.");
    if (request.faces.empty() && !request.box) return split_status(Severity::Blocking, "UI.SPLIT.NOTHING", "Select the faces to split off first.");
    if (request.piece_box && !request.box) return split_status(Severity::Blocking, "UI.SPLIT.NOTHING", "Keeping both halves needs the slice's plane.");
    if (split_slice_keeps_one()) request.piece_box.reset();
    if (request.box) request.delete_faces = !request.piece_box;
    check_material_cache();
    const model::Document& doc = document();

    const model::Actor* selected = model::find_actor(doc, request.actor);
    if (selected == nullptr) return split_status(Severity::Blocking, "UI.SPLIT.NOT_A_PROP", "Pick a static prop to split.");
    if (!model::physics::components(*selected).empty()) {
        return split_status(Severity::Blocking, "UI.SPLIT.PHYSICS", shown_object_name(*selected) + " is a physics object; its model is its physics body's, so it can't be split.");
    }
    if (runs_script(*selected)) {
        return split_status(Severity::Blocking, "UI.SPLIT.SCRIPTED", shown_object_name(*selected) + " runs a script that may switch its model, so it can't be split.");
    }
    const std::optional<Placement> chosen = placement_of(*selected, *asset_field);
    if (!chosen) return split_status(Severity::Blocking, "UI.SPLIT.NOT_A_PROP", shown_object_name(*selected) + " is not a static prop, so it has no faces to split.");

    const model::Resource* chosen_mesh = resource_named(doc, model::ResourceKind::Mesh, chosen->model);
    const u64 root = chosen_mesh != nullptr ? 0 : root_of(doc, chosen->model);
    std::shared_ptr<render::MeshBlobs> root_bytes;
    model::Sha256 root_sha{};
    if (chosen_mesh == nullptr) {
        root_bytes = std::make_shared<render::MeshBlobs>();
        if (!corpus_models().fetch(Symbol64{root}, *root_bytes)) {
            return split_status(Severity::Blocking, "MODEL.ROOT.MISSING", "Model " + foundation::id_name(root, foundation::IdKind::Model) + " is not in the game files this editor reads.");
        }
        std::vector<u8> bytes = root_bytes->header;
        bytes.insert(bytes.end(), root_bytes->gpu.begin(), root_bytes->gpu.end());
        Result<model::Sha256> sha = persist::sha256(bytes);
        if (!sha.has_value()) return from(sha.diagnostics());
        root_sha = sha.value();
    }
    const auto recipe_of = [&](u64 model) -> const model::ModelEditBody* {
        const model::Resource* r = resource_named(doc, model::ResourceKind::ModelEdit, model);
        return r != nullptr ? &std::get<model::ModelEditBody>(r->body) : nullptr;
    };
    if (const model::ModelEditBody* recipe = recipe_of(chosen->model); recipe != nullptr && recipe->base_sha != root_sha) {
        return split_status(Severity::Blocking, "MODEL.STALE_BASE", "The game model this prop's copy was made from has changed since, so it can't be split.");
    }

    // The props to cut, grouped by the model they draw now; the selected prop's group first.
    std::unordered_map<u64, u32> model_users;
    std::vector<u64> order{chosen->model};
    std::unordered_map<u64, std::vector<Placement>> by_model{{chosen->model, {*chosen}}};
    std::size_t physics = 0, scripted = 0, stale = 0;
    for (const model::Actor& a : doc.actors) {
        const std::optional<Placement> p = placement_of(a, *asset_field);
        if (!p) continue;
        ++model_users[p->model];
        if (!request.every_copy || a.id == chosen->actor) continue;
        const bool same = chosen_mesh != nullptr || split_count_by_asset() ? p->model == chosen->model : root_of(doc, p->model) == root
                                                                                   && resource_named(doc, model::ResourceKind::Mesh, p->model) == nullptr;
        if (!same) continue;
        if (!model::physics::components(a).empty()) { ++physics; continue; }
        if (runs_script(a)) { ++scripted; continue; }
        if (const model::ModelEditBody* recipe = recipe_of(p->model); recipe != nullptr && recipe->base_sha != root_sha) { ++stale; continue; }
        auto [it, added] = by_model.try_emplace(p->model);
        if (added) order.push_back(p->model);
        it->second.push_back(*p);
    }

    const std::string map = edit_map_name();
    std::unordered_set<u64> taken_names;
    for (const model::Resource& r : doc.resources) taken_names.insert(static_cast<u64>(r.name));
    for (const model::Actor& a : doc.actors) taken_names.insert(static_cast<u64>(a.nodeid));
    const auto mint = [&](const auto& key_for) -> std::optional<std::pair<u64, std::string>> {
        for (u32 n = 0; n < 1'000'000; ++n) {
            Result<keys::MapScopedKey> key = key_for(n);
            if (!key.has_value()) return std::nullopt;
            if (taken_names.insert(static_cast<u64>(key.value().hash)).second) return std::pair{static_cast<u64>(key.value().hash), key.value().name};
        }
        return std::nullopt;
    };
    const auto no_name = [] { return split_status(Severity::Blocking, "UI.SPLIT.NAME", "This map has no name to file the split models under. Name the map first."); };

    auto pending = std::make_shared<PendingSplit>();
    SplitInputs inputs;
    std::vector<codecs::ModelCopy> copies;
    for (const u64 model : order) {
        std::vector<Placement>& props = by_model.at(model);
        PendingSplit::Group group;
        SplitGroup job;
        job.model = model;
        const model::Resource* own = resource_named(doc, model::ResourceKind::ModelEdit, model);
        if (own == nullptr) own = resource_named(doc, model::ResourceKind::Mesh, model);
        group.kind = chosen_mesh != nullptr ? model::ResourceKind::Mesh : model::ResourceKind::ModelEdit;
        if (const model::ModelEditBody* recipe = recipe_of(model)) job.recipe = *recipe;
        if (chosen_mesh != nullptr) {
            job.mesh = std::get<model::MeshBody>(chosen_mesh->body);
            job.mesh_id = chosen_mesh->id;
        }
        if (own != nullptr && model_users[model] == props.size()) {
            group.in_place = own->id;
            job.rest_key = model;
        } else {
            const auto key = mint([&](u32 n) { return keys::map_scoped(map, "derived/model/", foundation::HexKey(chosen_mesh != nullptr ? model : root), "/" + std::to_string(n)); });
            if (!key) return no_name();
            job.rest_key = key->first;
            copies.push_back({job.rest_key, model});
        }
        if (!request.delete_faces) {
            const auto key = mint([&](u32 n) { return keys::map_scoped(map, "derived/model/", foundation::HexKey(chosen_mesh != nullptr ? model : root), "/" + std::to_string(n)); });
            if (!key) return no_name();
            job.piece_key = key->first;
            copies.push_back({job.piece_key, model});
        }
        if (own != nullptr) pending->read_resources.insert(static_cast<u32>(own->id));
        for (const Placement& p : props) {
            pending->read_actors.insert(static_cast<u32>(p.actor));
            job.props.push_back(static_cast<u64>(p.nodeid));
            job.poses.push_back(model::find_actor(doc, p.actor)->transform);
            if (request.delete_faces) continue;
            const model::Actor& source = *model::find_actor(doc, p.actor);
            const std::string shown = persistence::shown_actor_name(source.name);
            std::string base = shown.substr(shown.find_last_of('/') + 1);
            if (base.empty()) base = "prop";
            const auto piece = mint([&](u32 n) { return keys::map_scoped(map, base + "_piece_" + std::to_string(n)); });
            if (!piece) return no_name();
            job.pieces.push_back(piece->first);
            group.piece_names.push_back(piece->second);
        }
        group.props = std::move(props);
        pending->groups.push_back(std::move(group));
        inputs.groups.push_back(job);
    }

    Result<std::optional<model::BodyPatch>> rows = codecs::copied_model_rows(doc, copies);
    if (!rows.has_value()) return from(rows.diagnostics());
    for (std::string_view type : {codecs::static_instance_emitter().type_name, codecs::lightmap_uv_emitter().type_name,
                                  codecs::bvh_emitter().type_name, codecs::material_types_emitter().type_name}) {
        if (const model::Resource* r = opaque(doc, type)) {
            pending->read_resources.insert(static_cast<u32>(r->id));
            inputs.tables.resources.push_back(*r);
        }
    }
    if (rows.value()) {
        for (model::Resource& r : inputs.tables.resources) {
            if (r.kind != rows.value()->kind || r.name != rows.value()->name) continue;
            inputs.static_instances_before = std::get<model::OpaqueBody>(std::move(r.body));
            r.body = std::move(rows.value()->after);
        }
    }
    pending->skipped = refused_line(physics, scripted, stale);
    pending->request = request;
    pending->job_groups = inputs.groups;

    inputs.faces = std::move(request.faces);
    if (const model::ModelEditBody* recipe = recipe_of(chosen->model)) inputs.selected_recipe = *recipe;
    inputs.root = root;
    inputs.root_bytes = std::move(root_bytes);
    inputs.root_sha = root_sha;
    inputs.delete_piece = request.delete_faces;
    inputs.cut_collision = request.cut_collision;
    inputs.cut_depth = request.cut_depth;
    inputs.box = request.box;
    inputs.piece_box = request.piece_box;
    inputs.caps = request.caps;
    inputs.soups_from_tables = chosen_mesh == nullptr;
    inputs.author_bodies = true;
    inputs.label = request.box ? "Box cut" : request.delete_faces ? "Delete faces" : "Split off faces";
    pending->job = std::make_unique<SplitJob>(std::move(inputs));
    pending_split_ = std::move(pending);
    return {};
}

bool EditorController::split_ready() const { return pending_split_ != nullptr && pending_split_->job->ready(); }

Status EditorController::apply_split() {
    if (pending_split_ == nullptr) return split_status(Severity::Blocking, "UI.SPLIT.NOTHING", "No split is running.");
    const std::shared_ptr<PendingSplit> pending = std::move(pending_split_);
    SplitResult result = pending->job->wait();
    split_job_time_ = result.elapsed;
    if (!result.status.ok()) return result.status;
    const std::optional<FieldId> asset_field = codecs::record_field_id(codecs::static_instance_system(), "asset");

    // The job read copies: an edit to any of them, or to one of the props, since start makes the result stale.
    pending_split_ = pending;
    publish_changes();
    pending_split_.reset();
    if (pending->stale) return split_status(Severity::Blocking, "UI.SPLIT.STALE", "The level changed while the split was being worked out; split again.");

    const bool deleting = pending->request.delete_faces;
    const std::string label = pending->request.box ? "Box cut" : deleting ? "Delete faces" : "Split off faces";
    const CommandId key{0x4000'0000'0000'0000ull | ++paste_serial_};
    const std::size_t depth = session_.commands().undo_depth();
    // The steps publish once, at the end: per step, the validator and the listeners would each run ten times.
    struct HoldPublish {
        bool& held;
        explicit HoldPublish(bool& flag) : held(flag) { held = true; }
        ~HoldPublish() { held = false; }
    } hold(hold_publish_);
    const auto take_back = [&](Status failed) {
        // Dropped, not undone: an undo would leave the refused part of the split on the redo list and in the history.
        while (session_.commands().undo_depth() > depth && session_.drop_last_command(depth)) {}
        publish_changes();
        return failed;
    };
    const auto step = [&](Result<persist::AuthoredCommand> authored) { return apply_grouped(std::move(authored), key, label, "split"); };

    std::vector<persist::ResourceChange> in_place;
    std::size_t props = 0;
    for (std::size_t g = 0; g < pending->groups.size(); ++g) {
        const PendingSplit::Group& group = pending->groups[g];
        SplitGroupResult& out = result.groups[g];
        if (out.skipped) continue;
        props += group.props.size();
        const SplitGroup& job = pending->job_groups[g];
        const auto fragment = [](SplitPart& part) {
            return part.edit ? model::ModelFragment{std::move(*part.edit)} : model::ModelFragment{std::move(*part.mesh)};
        };
        if (group.in_place) {
            in_place.push_back({*group.in_place, fragment(out.rest)});
        } else if (Status s = step(persist::author_resource_add(document(), group.kind, static_cast<ResourceNameHash>(job.rest_key), fragment(out.rest), label));
                   !s.ok()) {
            return take_back(s);
        }
        if (!deleting) {
            if (Status s = step(persist::author_resource_add(document(), group.kind, static_cast<ResourceNameHash>(job.piece_key), fragment(out.piece), label));
                !s.ok())
                return take_back(s);
        }
    }
    if (props == 0) return split_status(Severity::Info, "UI.SPLIT.NONE", "None of the props has the selected faces any more.");
    if (!in_place.empty()) {
        if (Status s = step(persist::author_resource_set(document(), in_place, label)); !s.ok()) return take_back(s);
    }
    for (persist::AuthoredCommand& body : result.body_commands) {
        if (Status s = step(Result<persist::AuthoredCommand>(std::move(body))); !s.ok()) return take_back(s);
    }

    std::vector<ActorNameHash> pieces;
    std::vector<persist::AuthoredCommand> repoint;
    for (std::size_t g = 0; g < pending->groups.size(); ++g) {
        const PendingSplit::Group& group = pending->groups[g];
        const SplitGroup& job = pending->job_groups[g];
        if (result.groups[g].skipped) continue;
        for (std::size_t p = 0; p < group.props.size(); ++p) {
            const Placement& prop = group.props[p];
            if (!deleting) {
                Result<persist::AuthoredCommand> piece = persist::author_split_piece(document(), prop.actor, group.piece_names[p], job.piece_key, label);
                const Status s = pending->request.piece_box && split_slice_two_steps() ? apply_authored(std::move(piece), "split") : step(std::move(piece));
                if (!s.ok()) return take_back(s);
                pieces.push_back(static_cast<ActorNameHash>(job.pieces[p]));
            }
            if (job.rest_key == job.model) continue;
            model::FieldValue value = prop.asset;
            value.v = Symbol64{job.rest_key};
            Result<persist::AuthoredCommand> set =
                persist::author_set_field(prop.actor, prop.nodeid, prop.system, prop.instance, *asset_field, std::move(value), prop.asset, label);
            if (!set.has_value()) return take_back(from(set.diagnostics()));
            repoint.push_back(std::move(set.value()));
        }
    }
    if (!repoint.empty()) {
        if (Status s = step(persist::author_compound(std::move(repoint), label)); !s.ok()) return take_back(s);
    }
    if (Status s = repool_static_instances(key); !s.ok()) return take_back(s);
    publish_changes();

    std::vector<ActorId> placed;
    for (const ActorNameHash nodeid : pieces)
        if (const model::Actor* a = model::find_actor_by_nodeid(document(), nodeid)) placed.push_back(a->id);
    if (!placed.empty()) select(placed, SelectMode::Replace);

    Status done;
    for (const Diagnostic& d : result.status.diagnostics()) {
        if (d.severity == Severity::Info) done.add(d);
    }
    const std::string where = std::to_string(props) + (props == 1 ? " prop." : " props.");
    if (pending->request.piece_box) {
        done.add({Severity::Info, "UI.CUT.SLICED",
                  std::to_string(result.taken_triangles) + " triangles cut along the plane, both halves kept, the other half as its own prop, in " + where,
                  {}, {}});
    } else if (pending->request.box) {
        done.add({Severity::Info, "UI.CUT.DONE",
                  std::to_string(result.taken_triangles) + " triangles clipped to the box, the parts inside it removed, in " + where, {}, {}});
    } else {
        done.add({Severity::Info, deleting ? "UI.SPLIT.DELETED" : "UI.SPLIT.DONE",
                  std::to_string(result.taken_triangles) + " triangles " + (deleting ? "deleted from " : "split off ") + where, {}, {}});
    }
    if (!pending->skipped.empty()) done.add({Severity::Warning, "UI.SPLIT.SKIPPED", pending->skipped, {}, {}});
    if (result.open_chains > 0) {
        done.add({Severity::Warning, "UI.CUT.OPEN",
                  "The cut crossed open geometry in " + std::to_string(result.open_chains)
                      + (result.open_chains == 1 ? " place" : " places") + "; those cut ends are left open (no cap).",
                  {}, {}});
    }
    return done;
}

Status EditorController::split_faces(SplitRequest request) {
    if (Status started = start_split(std::move(request)); !started.ok()) return started;
    return apply_split();
}

std::optional<bool> EditorController::collision_shape(ActorId id) const {
    const std::optional<FieldId> asset_field = codecs::record_field_id(codecs::static_instance_system(), "asset");
    const model::Document& doc = document();
    const model::Actor* actor = model::find_actor(doc, id);
    const std::optional<Placement> placement = actor && asset_field ? placement_of(*actor, *asset_field) : std::nullopt;
    const model::Resource* edit = placement ? resource_named(doc, model::ResourceKind::ModelEdit, placement->model) : nullptr;
    if (edit == nullptr || std::get<model::ModelEditBody>(edit->body).kept.empty()) return std::nullopt;
    const model::OpaqueBody* body = opaque_body(doc, codecs::bvh_emitter().type_name);
    if (body == nullptr) return std::nullopt;
    Result<codecs::BvhModel> bvh = codecs::bvh_model_from_body(*body);
    if (!bvh.has_value()) return std::nullopt;
    const codecs::CarriedCollision* carried = codecs::carried_collision_of(bvh.value(), placement->model);
    if (carried == nullptr) return std::nullopt;
    return carried->visible_faces;
}

Status EditorController::set_collision_shape(ActorId id, bool visible_faces) {
    if (!session_.is_open()) return split_status(Severity::Blocking, "UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const std::optional<FieldId> asset_field = codecs::record_field_id(codecs::static_instance_system(), "asset");
    const model::Document& doc = document();
    const model::Actor* actor = model::find_actor(doc, id);
    const std::optional<Placement> placement = actor && asset_field ? placement_of(*actor, *asset_field) : std::nullopt;
    const model::Resource* edit = placement ? resource_named(doc, model::ResourceKind::ModelEdit, placement->model) : nullptr;
    if (edit == nullptr || std::get<model::ModelEditBody>(edit->body).kept.empty()) {
        const std::string who = actor != nullptr && !actor->name.empty() ? shown_object_name(*actor) : std::string("This prop");
        if (!visible_faces) return split_status(Severity::Info, "UI.COLLISION.WHOLE_MODEL", who + " is not a split part, so it already collides with its whole model.");
        return split_status(Severity::Blocking, "UI.COLLISION.NOT_A_PART",
                            who + " is not a split part, so its collision is its whole model's. Use the whole model, or split off faces first.");
    }
    const model::ModelEditBody& recipe = std::get<model::ModelEditBody>(edit->body);
    const model::Resource* bvh_res = opaque(doc, codecs::bvh_emitter().type_name);
    Result<codecs::BvhModel> bvh = bvh_res != nullptr ? codecs::bvh_model_from_body(std::get<model::OpaqueBody>(bvh_res->body))
                                                      : Result<codecs::BvhModel>(std::vector<Diagnostic>{});
    if (!bvh.has_value()) return split_status(Severity::Blocking, "UI.COLLISION.NO_MODEL", "This level has no collision model to change.");
    const u64 root = static_cast<u64>(recipe.base);
    const std::optional<codecs::CarriedCollision> stock = root_soup(bvh.value(), opaque_body(doc, codecs::material_types_emitter().type_name), root);
    if (!stock) return split_status(Severity::Blocking, "UI.COLLISION.NO_SOUP", "The game gives this model no collision to cut.");
    check_material_cache();
    render::MeshBlobs root_bytes;
    if (!corpus_models().fetch(Symbol64{root}, root_bytes)) {
        return split_status(Severity::Blocking, "MODEL.ROOT.MISSING", "Model " + foundation::id_name(root, foundation::IdKind::Model) + " is not in the game files this editor reads.");
    }
    std::optional<codecs::CarriedCollision> soup = part_soup(root_bytes, recipe.kept, *stock, visible_faces);
    if (!soup) return split_status(Severity::Blocking, "MODEL.ROOT.MISSING", "Model " + foundation::id_name(root, foundation::IdKind::Model) + " could not be read.");
    soup->asset = placement->model;
    const codecs::CarriedCollision carry[] = {*soup};
    std::optional<model::BodyPatch> patch = codecs::split_collision_patch(doc, {}, carry);
    if (!patch) return split_status(Severity::Blocking, "UI.COLLISION.NO_MODEL", "This level has no collision model to change.");
    return apply_authored(persist::author_set_resource_body(bvh_res->id, bvh_res->name, std::move(patch->after), std::move(patch->before),
                                                            visible_faces ? "Match visible faces" : "Cut collision"),
                          "collision shape");
}

}  // namespace echo::ui

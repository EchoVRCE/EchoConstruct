#include <echo/document-model/command_stack.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/foundation/document_names.hpp>
#include <string>
#include <thread>
#include <vector>
#include <echo/document-model/commands.hpp>
#include <tuple>

#include <echo/document-model/doc_index.hpp>
#include <echo/document-model/platform_points.hpp>
#include <echo/document-model/slot_shift.hpp>

#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <optional>
#include <utility>

namespace echo::model {

void CommandStack::Bound::rebuild_index() noexcept {
    perf::PhaseScope phase(perf::Phase::bound_rebuild_index);
    ++perf::counters().bound_index_rebuilds;
    by_id_.clear();
    by_nodeid_.clear();
    by_id_.reserve(doc->actors.size() * 2);
    by_nodeid_.reserve(doc->actors.size() * 2);
    for (std::size_t i = 0; i < doc->actors.size(); ++i) {
        by_id_[static_cast<u32>(doc->actors[i].id)] = static_cast<u32>(i);
        by_nodeid_[static_cast<u64>(doc->actors[i].nodeid)] = static_cast<u32>(i);
    }
}

// A changed actor COUNT is the only way the key SET can differ from the index, and it is one
// comparison to detect.
void CommandStack::Bound::ensure_index() noexcept {
    if (by_id_.size() != doc->actors.size()) rebuild_index();
}

void CommandStack::Bound::note_actor_added() noexcept {
    const u32 at = static_cast<u32>(doc->actors.size() - 1);
    by_id_[static_cast<u32>(doc->actors[at].id)] = at;
    by_nodeid_[static_cast<u64>(doc->actors[at].nodeid)] = at;
}

void CommandStack::Bound::record(DeltaKind kind, ActorId actor, ResourceId resource, LightId light) {
    ++perf::counters().deltas_emitted;
    looks_changed = looks_changed || (kind != DeltaKind::TransformChanged && kind != DeltaKind::LightChanged);
    if (index != nullptr) {
        switch (kind) {
        case DeltaKind::ActorAdded:
        case DeltaKind::ComponentChanged:
        case DeltaKind::TransformChanged: index->mark_dirty(actor); break;
        case DeltaKind::ActorRemoved: index->mark_removed(actor); break;
        case DeltaKind::ResourceChanged:
        case DeltaKind::LookChanged:
            if (resource != ResourceId{0}) index->mark_resource(resource);
            break;
        default: break;
        }
    }
    if (!deltas.empty() && deltas.front().kind == DeltaKind::Reset) return;
    if (kind == DeltaKind::ActorAdded) {
        added_in_batch.insert(static_cast<u32>(actor));
    } else if (kind != DeltaKind::ActorRemoved && actor != ActorId{0} &&
               added_in_batch.contains(static_cast<u32>(actor))) {
        return;
    }
    const SceneDelta delta{kind, actor, resource, light};
    if (!deltas.empty() && deltas.back() == delta) return;
    if (deltas.size() >= kMaxPendingDeltas) {
        deltas.assign(1, SceneDelta{DeltaKind::Reset, {}, {}});
        added_in_batch.clear();
        return;
    }
    deltas.push_back(delta);
}

void CommandStack::Bound::note_nodeid_changed(ActorNameHash from, ActorNameHash to,
                                              ActorId id) noexcept {
    const auto it = by_id_.find(static_cast<u32>(id));
    if (it == by_id_.end()) return;
    by_nodeid_.erase(static_cast<u64>(from));
    by_nodeid_[static_cast<u64>(to)] = it->second;
}

Actor* CommandStack::Bound::actor_mut(ActorId id) noexcept {
    if (index != nullptr) {
        const std::optional<std::size_t> at = index->position(id);
        return at ? &doc->actors[*at] : nullptr;
    }
    ensure_index();
    auto it = by_id_.find(static_cast<u32>(id));
    if (it == by_id_.end()) return nullptr;
    if (it->second < doc->actors.size() && doc->actors[it->second].id == id) {
        return &doc->actors[it->second];
    }
    rebuild_index();   // the vector was reordered outside the facade
    it = by_id_.find(static_cast<u32>(id));
    return it == by_id_.end() ? nullptr : &doc->actors[it->second];
}

const Actor* CommandStack::Bound::actor_by_nodeid(ActorNameHash nodeid) noexcept {
    if (index != nullptr) {
        index->sync(*doc);   // actors created earlier in this command are not in the nodeid lists until synced
        const std::optional<ActorId> id = index->by_nodeid(nodeid);
        return id ? actor_mut(*id) : nullptr;
    }
    ensure_index();
    auto it = by_nodeid_.find(static_cast<u64>(nodeid));
    if (it == by_nodeid_.end()) return nullptr;
    if (it->second < doc->actors.size() && doc->actors[it->second].nodeid == nodeid) {
        return &doc->actors[it->second];
    }
    rebuild_index();
    it = by_nodeid_.find(static_cast<u64>(nodeid));
    return it == by_nodeid_.end() ? nullptr : &doc->actors[it->second];
}

Resource* CommandStack::Bound::resource_mut(ResourceId id) noexcept {
    for (Resource& r : doc->resources) {
        if (r.id == id) return &r;
    }
    return nullptr;
}

void CommandStack::Bound::reject(const char* code, std::string message, std::string subject) {
    diags.push_back({Severity::Blocking, code, std::move(message), std::move(subject), {}});
}

void CommandStack::Bound::touch(ResourceKind kind, ResourceNameHash name, bool native) {
    const ResourceKey key{kind, name};
    u64& gen = gens[key];
    if (recording != nullptr) {
        const auto link = std::find_if(recording->begin(), recording->end(), [&](const GenLink& l) { return l.key == key; });
        if (link == recording->end()) recording->push_back({key, gen, 0, native});
        else link->checked = link->checked || native;
    }
    gen = next_gen++;
    if (!native && index != nullptr && key == rows_resource) index->rows_stale();
}

bool CommandStack::Bound::verify_by_environment() noexcept {
#ifdef _MSC_VER
    char*       value = nullptr;
    std::size_t size = 0;
    if (_dupenv_s(&value, &size, "ECHO_VERIFY_EDITS") != 0 || value == nullptr) return false;
    const bool on = value[0] == '1';
    std::free(value);
    return on;
#else
    const char* value = std::getenv("ECHO_VERIFY_EDITS");
    return value != nullptr && value[0] == '1';
#endif
}

// Levels hold at most a few hundred lights and an edit touches one, so a scan beats keeping an index in step.
SceneLight* CommandStack::Bound::light_mut(LightId id) noexcept {
    for (SceneLight& light : doc->lights) {
        if (light.id == id) return &light;
    }
    return nullptr;
}

// ─────────────────────────────────────────────────────────────────────────────
// DocumentEditor — the granular facade
// ─────────────────────────────────────────────────────────────────────────────
ActorId DocumentEditor::create_actor(ActorNameHash nodeid) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    if (b.actor_by_nodeid(nodeid) != nullptr) {
        b.reject("DM.EDIT.DUP_NODEID",
                 "an actor with this nodeid already exists; the engine's actor table is keyed on it",
                 {});
        return ActorId{0};
    }
    Actor actor;
    actor.id = ActorId{b.next_actor++};
    actor.nodeid = nodeid;
    b.doc->actors.push_back(std::move(actor));
    if (b.index != nullptr) b.index->note_actor_inserted(b.doc->actors.size() - 1);
    else b.note_actor_added();
    b.record(DeltaKind::ActorAdded, b.doc->actors.back().id);
    return b.doc->actors.back().id;
}

void DocumentEditor::restore_actor(ActorId id, ActorNameHash nodeid,
                                   std::optional<std::size_t> position) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    if (id == ActorId{0}) {
        b.reject("DM.EDIT.NO_ACTOR", "restore_actor needs the id the actor had; 0 is never issued", {});
        return;
    }
    if (b.actor_mut(id) != nullptr) {
        b.reject("DM.EDIT.ACTOR_LIVE", "restore_actor on an id that is still in the document", {});
        return;
    }
    if (b.actor_by_nodeid(nodeid) != nullptr) {
        b.reject("DM.EDIT.DUP_NODEID",
                 "an actor with this nodeid already exists; the engine's actor table is keyed on it",
                 {});
        return;
    }
    // A journal replayed onto a reopened document can restore an id past the reseeded counter.
    b.next_actor = std::max(b.next_actor, static_cast<u32>(id) + 1);
    Actor actor;
    actor.id = id;
    actor.nodeid = nodeid;
    auto& actors = b.doc->actors;
    if (position && *position < actors.size()) {
        actors.insert(actors.begin() + static_cast<std::ptrdiff_t>(*position), std::move(actor));
        if (b.index != nullptr) b.index->note_actor_inserted(*position);
        else b.rebuild_index();   // every index from the inserted row on moved
    } else {
        actors.push_back(std::move(actor));
        if (b.index != nullptr) b.index->note_actor_inserted(b.doc->actors.size() - 1);
    else b.note_actor_added();
    }
    b.record(DeltaKind::ActorAdded, id);
}

void DocumentEditor::remove_actor(ActorId id) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    auto& actors = b.doc->actors;
    if (b.index != nullptr) {
        b.index->sync(*b.doc);
        const std::optional<std::size_t> at = b.index->position(id);
        if (!at) {
            b.reject("DM.EDIT.NO_ACTOR", "remove_actor on an id this document does not contain", {});
            return;
        }
        const std::span<const ActorId> listed = b.index->children(id);
        const std::vector<ActorId>     children(listed.begin(), listed.end());
        actors.erase(actors.begin() + static_cast<std::ptrdiff_t>(*at));
        perf::counters().bytes_shifted += (actors.size() - *at) * sizeof(Actor);
        b.index->note_actor_erased(*at);
        b.record(DeltaKind::ActorRemoved, id);
        for (const ActorId child : children) {
            Actor* a = b.actor_mut(child);
            if (a == nullptr || a->parent != id) continue;
            a->parent.reset();
            b.record(DeltaKind::TransformChanged, a->id);
        }
        return;
    }
    const auto it = std::find_if(actors.begin(), actors.end(),
                                 [id](const Actor& a) { return a.id == id; });
    if (it == actors.end()) {
        b.reject("DM.EDIT.NO_ACTOR", "remove_actor on an id this document does not contain", {});
        return;
    }
    actors.erase(it);
    b.record(DeltaKind::ActorRemoved, id);
    for (Actor& a : actors) {
        if (a.parent == id) {
            a.parent.reset();
            b.record(DeltaKind::TransformChanged, a.id);
        }
    }
    b.rebuild_index();   // every index past the erased row moved
}

// name and nodeid are ONE fact with two seats (03 §4.0): nodeid == rad_hash(name). They are written
// together here so they cannot drift, which is the same rule the codecs apply to a mirrored on-disk
// table.
void DocumentEditor::set_actor_name(ActorId id, std::string_view name) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    Actor* actor = b.actor_mut(id);
    if (actor == nullptr) {
        b.reject("DM.EDIT.NO_ACTOR", "set_actor_name on an unknown actor", std::string(name));
        return;
    }
    const auto nodeid = static_cast<ActorNameHash>(static_cast<u64>(rad_hash(name)));
    const Actor* clash = b.actor_by_nodeid(nodeid);
    if (clash != nullptr && clash != actor) {
        b.reject("DM.EDIT.DUP_NODEID", "another actor already hashes to this name", std::string(name));
        return;
    }
    const ActorNameHash previous = actor->nodeid;
    actor->name.assign(name);
    actor->nodeid = nodeid;
    b.note_nodeid_changed(previous, nodeid, id);
    b.record(DeltaKind::ComponentChanged, id);
}

void DocumentEditor::set_actor_transform(ActorId id, const Trs& trs) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    if (Actor* actor = b.actor_mut(id)) {
        actor->transform = trs;
        b.record(DeltaKind::TransformChanged, id);
    } else {
        b.reject("DM.EDIT.NO_ACTOR", "set_actor_transform on an unknown actor", {});
    }
}

void DocumentEditor::set_actor_parent(ActorId id, std::optional<ActorId> parent) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    Actor* actor = b.actor_mut(id);
    if (actor == nullptr) {
        b.reject("DM.EDIT.NO_ACTOR", "set_actor_parent on an unknown actor", {});
        return;
    }
    if (parent.has_value()) {
        if (*parent == id) {
            b.reject("DM.EDIT.PARENT_CYCLE", "an actor cannot be its own parent", actor->name);
            return;
        }
        const Actor* walk = b.actor_mut(*parent);
        if (walk == nullptr) {
            b.reject("DM.EDIT.NO_ACTOR", "set_actor_parent names an unknown parent", actor->name);
            return;
        }
        for (std::size_t hops = 0; walk != nullptr && walk->parent.has_value(); ++hops) {
            if (hops > b.doc->actors.size()) break;
            walk = b.actor_mut(*walk->parent);
            if (walk == actor) {
                b.reject("DM.EDIT.PARENT_CYCLE", "reparenting would close a cycle", actor->name);
                return;
            }
        }
    }
    actor->parent = parent;
    b.record(DeltaKind::TransformChanged, id);
}

void DocumentEditor::set_actor_visible(ActorId id, bool visible) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    if (Actor* actor = b.actor_mut(id)) {
        actor->visible = visible;
        b.record(DeltaKind::ComponentChanged, id);
    } else {
        b.reject("DM.EDIT.NO_ACTOR", "set_actor_visible on an unknown actor", {});
    }
}

void DocumentEditor::create_component(ActorId id, CsNameHash system, Symbol64 instance_name) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    Actor* actor = b.actor_mut(id);
    if (actor == nullptr) {
        b.reject("DM.EDIT.NO_ACTOR", "create_component on an unknown actor", {});
        return;
    }
    // The key is (system, name): two systems on one actor MAY share a name and the engine depends
    // on it (SR-G2-UNIQUENAME2). A duplicate inside ONE system is still refused — that system's key
    // table rejects the insert and the component becomes unaddressable.
    if (find_component(*actor, system, instance_name) != nullptr) {
        b.reject("DM.EDIT.DUP_COMPONENT",
                 "this component system already has an instance of this name on the actor; its "
                 "sorted key table rejects the second insert, so the component would be "
                 "unreachable. Pick a free name with unique_instance_name().",
                 actor->name);
        return;
    }
    ComponentInstance comp;
    comp.system = system;
    comp.instance_name = instance_name;
    actor->components.push_back(std::move(comp));
    b.record(DeltaKind::ComponentChanged, id);
}

void DocumentEditor::remove_component(ActorId id, CsNameHash system, Symbol64 instance_name) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    Actor* actor = b.actor_mut(id);
    if (actor == nullptr) {
        b.reject("DM.EDIT.NO_ACTOR", "remove_component on an unknown actor", {});
        return;
    }
    auto& comps = actor->components;
    const auto it = std::find_if(comps.begin(), comps.end(), [&](const ComponentInstance& c) {
        return c.system == system && c.instance_name == instance_name;
    });
    if (it == comps.end()) {
        b.reject("DM.EDIT.NO_COMPONENT",
                 "remove_component names a (system, instance name) this actor does not carry",
                 actor->name);
        return;
    }
    comps.erase(it);
    b.record(DeltaKind::ComponentChanged, id);
}

// ★ RENAMING SPANS SYSTEMS BY DESIGN, and this signature is the enforcement.
//
//   CBaseInstanceModelCS::InitBaseInstanceModelCI loads ONE CSymbol64 and passes it to the
//   Transform, FrustumCull and OcclusionCull lookups on the same actor. So an actor's co-named set
//   is ONE name with several seats, and renaming a single seat silently unbinds the instance model:
//   it compiles, it imports, it exports byte-exact, and the geometry stops drawing. That is the
//   worst failure shape this project has — it passes every offline check and breaks the product.
//
//   The API therefore takes NO system. Renaming one member alone is not something a caller can
//   express, rather than something a caller is asked to remember.
void DocumentEditor::rename_component(ActorId id, Symbol64 old_name, Symbol64 new_name) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    Actor* actor = b.actor_mut(id);
    if (actor == nullptr) {
        b.reject("DM.EDIT.NO_ACTOR", "rename_component on an unknown actor", {});
        return;
    }
    if (old_name == new_name) return;

    std::vector<ComponentInstance*> renaming;
    for (ComponentInstance& c : actor->components) {
        if (c.instance_name == old_name) renaming.push_back(&c);
    }
    if (renaming.empty()) {
        b.reject("DM.EDIT.NO_COMPONENT", "rename_component on a name the actor does not carry",
                 actor->name);
        return;
    }
    // Every seat must be free under the new name in ITS OWN system, or the rename would create the
    // within-system duplicate SR-G2-UNIQUENAME2 makes unaddressable. All-or-nothing: a partial
    // rename is the very split this function exists to prevent.
    for (const ComponentInstance* c : renaming) {
        if (find_component(*actor, c->system, new_name) != nullptr) {
            b.reject("DM.EDIT.DUP_COMPONENT",
                     "one of the co-named components would collide with an existing instance of the "
                     "same name inside its own component system, so the whole rename is refused — "
                     "renaming only the others would break the instance-model binding",
                     actor->name);
            return;
        }
    }
    for (ComponentInstance* c : renaming) c->instance_name = new_name;
    b.record(DeltaKind::ComponentChanged, id);
}

void DocumentEditor::set_field(ActorId id, CsNameHash system, Symbol64 instance_name, FieldId field,
                              FieldValue value) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    Actor* actor = b.actor_mut(id);
    if (actor == nullptr) {
        b.reject("DM.EDIT.NO_ACTOR", "set_field on an unknown actor", {});
        return;
    }
    ComponentInstance* comp = nullptr;
    for (ComponentInstance& c : actor->components) {
        if (c.system == system && c.instance_name == instance_name) {
            comp = &c;
            break;
        }
    }
    if (comp == nullptr) {
        b.reject("DM.EDIT.NO_COMPONENT",
                 "set_field names a (system, instance name) this actor does not carry", actor->name);
        return;
    }
    const PlatformPointFields* points = platform_point_fields_of(system);
    const bool                 looks_changed = b.looks_changed;
    b.record(DeltaKind::ComponentChanged, id);
    if (points != nullptr && (field == points->begin || field == points->end)) b.looks_changed = looks_changed;
    for (auto& entry : comp->fields) {
        if (entry.first == field) {
            entry.second = std::move(value);
            return;
        }
    }
    comp->fields.emplace_back(field, std::move(value));
}

ResourceId DocumentEditor::create_resource(ResourceKind kind, ResourceNameHash name) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    for (const Resource& r : b.doc->resources) {
        if (r.kind == kind && r.name == name) {
            b.reject("DM.EDIT.DUP_RESOURCE",
                     "a resource of this kind already carries this name; the package index is keyed "
                     "on (type, name)", {});
            return ResourceId{0};
        }
    }
    Resource res;
    res.id = ResourceId{b.next_resource++};
    res.kind = kind;
    res.name = name;
    b.doc->resources.push_back(std::move(res));
    b.touch(kind, name, false);
    b.record(kind == ResourceKind::PostProcessSettings ? DeltaKind::LookChanged : DeltaKind::ResourceChanged,
             {}, b.doc->resources.back().id);
    return b.doc->resources.back().id;
}

void DocumentEditor::restore_resource(ResourceId id, ResourceKind kind, ResourceNameHash name,
                                      std::optional<std::size_t> position) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    if (id == ResourceId{0}) {
        b.reject("DM.EDIT.NO_RESOURCE", "restore_resource needs the id the resource had; 0 is never issued", {});
        return;
    }
    for (const Resource& r : b.doc->resources) {
        if (r.id == id) {
            b.reject("DM.EDIT.RESOURCE_LIVE", "restore_resource on an id that is still in the document", {});
            return;
        }
        if (r.kind == kind && r.name == name) {
            b.reject("DM.EDIT.DUP_RESOURCE",
                     "a resource of this kind already carries this name; the package index is keyed "
                     "on (type, name)", {});
            return;
        }
    }
    b.next_resource = std::max(b.next_resource, static_cast<u32>(id) + 1);
    Resource res;
    res.id = id;
    res.kind = kind;
    res.name = name;
    auto& resources = b.doc->resources;
    const auto at = position && *position < resources.size() ? resources.begin() + static_cast<std::ptrdiff_t>(*position)
                                                              : resources.end();
    resources.insert(at, std::move(res));
    b.touch(kind, name, false);
    b.record(kind == ResourceKind::PostProcessSettings ? DeltaKind::LookChanged : DeltaKind::ResourceChanged, {}, id);
}

void DocumentEditor::remove_resource(ResourceId id) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    auto& resources = b.doc->resources;
    const auto it = std::find_if(resources.begin(), resources.end(),
                                 [id](const Resource& r) { return r.id == id; });
    if (it == resources.end()) {
        b.reject("DM.EDIT.NO_RESOURCE", "remove_resource on an id this document does not contain", {});
        return;
    }
    const bool look = it->kind == ResourceKind::PostProcessSettings;
    b.touch(it->kind, it->name, false);
    resources.erase(it);
    b.record(look ? DeltaKind::LookChanged : DeltaKind::ResourceChanged, {}, id);
}

// A resource BODY is admitted as a unit, deliberately (04 §5.2): a mesh body is 100k vertices and
// per-field admission would be absurd. Whether the body is genuinely modelled is measured by
// codec-corpus-roundtrip and model-reconstructs-bytes, not asserted by this signature.
void DocumentEditor::set_resource_body(ResourceId id, ModelFragment fragment) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    if (Resource* res = b.resource_mut(id)) {
        res->body = std::move(fragment);
        b.touch(res->kind, res->name, false);
        const bool look = res->kind == ResourceKind::PostProcessSettings;
        b.record(look ? DeltaKind::LookChanged : DeltaKind::ResourceChanged, {}, id);
    } else {
        b.reject("DM.EDIT.NO_RESOURCE", "set_resource_body on an unknown resource", {});
    }
}

namespace {

// The field `delta` rebuilds from `source`, or nothing when an op reaches past either input.
std::optional<std::vector<u8>> rebuilt(const std::vector<u8>& source, const ByteDelta& delta, std::size_t size) {
    std::vector<u8> out;
    out.reserve(size);
    std::size_t literal = 0;
    for (const DeltaOp& op : delta.ops) {
        if (op.from == kDeltaLiteral) {
            if (op.length > delta.literals.size() - literal) return std::nullopt;
            const auto at = delta.literals.begin() + static_cast<std::ptrdiff_t>(literal);
            out.insert(out.end(), at, at + static_cast<std::ptrdiff_t>(op.length));
            literal += op.length;
        } else {
            if (op.from > source.size() || op.length > source.size() - op.from) return std::nullopt;
            const auto at = source.begin() + static_cast<std::ptrdiff_t>(op.from);
            out.insert(out.end(), at, at + static_cast<std::ptrdiff_t>(op.length));
        }
        if (out.size() > size) return std::nullopt;
    }
    if (out.size() != size || literal != delta.literals.size()) return std::nullopt;
    return out;
}

}  // namespace

void DocumentEditor::splice_resource_fields(ResourceId id, std::span<const FieldDelta> fields, bool forward) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    Resource*   res = b.resource_mut(id);
    OpaqueBody* body = res != nullptr ? std::get_if<OpaqueBody>(&res->body) : nullptr;
    if (body == nullptr) {
        b.reject("DM.EDIT.NO_RESOURCE", "splice_resource_fields on an id that holds no opaque body", {});
        return;
    }
    std::vector<std::vector<u8>> results;
    results.reserve(fields.size());
    for (const FieldDelta& f : fields) {
        std::optional<std::vector<u8>> result;
        if (f.field < body->fields.size()) {
            const std::vector<u8>& bytes = body->fields[f.field].bytes;
            const bool holds = bytes.size() == (forward ? f.before_size : f.after_size)
                               && field_hash(bytes) == (forward ? f.before_hash : f.after_hash);
            if (holds) result = rebuilt(bytes, forward ? f.forward : f.backward, forward ? f.after_size : f.before_size);
        }
        if (!result || field_hash(*result) != (forward ? f.after_hash : f.before_hash)) {
            b.reject("DM.EDIT.SPLICE_STALE",
                     "a table edit does not match the table it rewrites (field " + std::to_string(f.field)
                         + "), so the table was left unchanged",
                     {});
            return;
        }
        results.push_back(std::move(*result));
    }
    for (std::size_t i = 0; i < fields.size(); ++i) body->fields[fields[i].field].bytes = std::move(results[i]);
    b.touch(res->kind, res->name, false);
    b.record(DeltaKind::ResourceChanged, {}, id);
}

namespace {

// One native patch applied to one body, all or nothing: a step that does not match rolls back the steps
// before it, so a refused patch leaves the body exactly as it was.
class NativeEdit {
public:
    NativeEdit(OpaqueBody& body, bool verify) noexcept : body_(body), verify_(verify) {}

    bool run(const BodyPatch& p, bool forward) {
        if (forward) {
            for (const FieldOp& op : p.field_ops)
                if (!field_op(op, false)) return roll_back();
            if (!sizes_hold(p)) return roll_back();
            for (const StridedAdjust& a : p.adjusts)
                if (!adjust(a, false)) return roll_back();
            for (const FieldSplice& s : p.field_splices)
                if (!splice(s, false)) return roll_back();
            return true;
        }
        for (auto s = p.field_splices.rbegin(); s != p.field_splices.rend(); ++s)
            if (!splice(*s, true)) return roll_back();
        if (!sizes_hold(p)) return roll_back();
        for (auto a = p.adjusts.rbegin(); a != p.adjusts.rend(); ++a)
            if (!adjust(*a, true)) return roll_back();
        for (auto op = p.field_ops.rbegin(); op != p.field_ops.rend(); ++op)
            if (!field_op(*op, true)) return roll_back();
        return true;
    }

private:
    enum class Did : u8 { Inserted, Erased, Moved, Adjusted, Spliced };
    struct Step {
        Did                  did{};
        u32                  from{};
        u32                  to{};
        const StridedAdjust* adjust{};
        const FieldSplice*   splice{};
        bool                 reverse{};
    };

    OpaqueRawField* field(u32 id) noexcept {
        for (OpaqueRawField& f : body_.fields)
            if (static_cast<u32>(f.id) == id) return &f;
        return nullptr;
    }

    bool field_op(const FieldOp& op, bool invert) {
        if (op.kind == FieldOp::Kind::Move) return invert ? move(op.to, op.index, op.field.id) : move(op.index, op.to, op.field.id);
        const bool inserts = (op.kind == FieldOp::Kind::Insert) != invert;
        return inserts ? insert(op.index, op.field) : erase(op.index, op.field);
    }

    bool insert(u32 index, const OpaqueRawField& f) {
        if (index > body_.fields.size() || field(static_cast<u32>(f.id)) != nullptr) return false;
        perf::counters().bytes_shifted += (body_.fields.size() - index) * sizeof(OpaqueRawField);
        body_.fields.insert(body_.fields.begin() + index, f);
        done_.push_back({Did::Inserted, index});
        return true;
    }

    bool erase(u32 index, const OpaqueRawField& expected) {
        if (index >= body_.fields.size()) return false;
        OpaqueRawField& f = body_.fields[index];
        if (f.id != expected.id || f.bytes.size() != expected.bytes.size()) return false;
        if (verify_ && (f.kind != expected.kind || f.bytes != expected.bytes)) return false;
        erased_.push_back(std::move(f));
        perf::counters().bytes_shifted += (body_.fields.size() - index - 1) * sizeof(OpaqueRawField);
        body_.fields.erase(body_.fields.begin() + index);
        done_.push_back({Did::Erased, index});
        return true;
    }

    bool move(u32 from, u32 to, FieldId id) {
        const std::size_t n = body_.fields.size();
        if (from >= n || to >= n || body_.fields[from].id != id) return false;
        rotate_field(from, to);
        done_.push_back({Did::Moved, from, to});
        return true;
    }

    void rotate_field(u32 from, u32 to) {
        const auto first = body_.fields.begin();
        if (from < to) std::rotate(first + from, first + from + 1, first + to + 1);
        else if (to < from) std::rotate(first + to, first + from, first + from + 1);
        perf::counters().bytes_shifted += (from < to ? to - from : from - to) * sizeof(OpaqueRawField);
    }

    bool sizes_hold(const BodyPatch& p) noexcept {
        for (const auto& [id, size] : p.sizes_before) {
            const OpaqueRawField* f = field(id);
            if (f == nullptr || f->bytes.size() != size) return false;
        }
        return true;
    }

    bool adjust(const StridedAdjust& a, bool subtract) {
        OpaqueRawField* f = field(a.field_id);
        if (f == nullptr || a.marked.size() != (static_cast<std::size_t>(a.rows) + 63) / 64) return false;
        if (a.rows != 0) {
            const u64 size = f->bytes.size();
            if (size < 4 || a.base > size - 4 || static_cast<u64>(a.rows - 1) * a.stride > size - 4 - a.base) return false;
            if (a.rows % 64 != 0 && (a.marked.back() >> (a.rows % 64)) != 0) return false;
        }
        add_words(*f, a, subtract);
        done_.push_back({Did::Adjusted, 0, 0, &a, nullptr, subtract});
        return true;
    }

    static void add_words(OpaqueRawField& f, const StridedAdjust& a, bool subtract) {
        const u32 step = static_cast<u32>(static_cast<u64>(a.delta));
        const u32 delta = subtract ? 0u - step : step;
        u64 written = 0;
        for (std::size_t w = 0; w < a.marked.size(); ++w) {
            for (u64 bits = a.marked[w]; bits != 0; bits &= bits - 1) {
                const u64 row = w * 64 + static_cast<u64>(std::countr_zero(bits));
                u8* at = f.bytes.data() + a.base + row * a.stride;
                u32 word;
                std::memcpy(&word, at, 4);
                word += delta;
                std::memcpy(at, &word, 4);
                ++written;
            }
        }
        perf::counters().words_adjusted += written;
    }

    bool splice(const FieldSplice& s, bool invert) {
        OpaqueRawField*        f = field(s.field_id);
        const std::vector<u8>& from = invert ? s.inserted : s.erased;
        if (f == nullptr || s.at > f->bytes.size() || from.size() > f->bytes.size() - s.at) return false;
        if (!from.empty() && std::memcmp(f->bytes.data() + s.at, from.data(), from.size()) != 0) return false;
        replace(f->bytes, s.at, from.size(), invert ? s.erased : s.inserted);
        done_.push_back({Did::Spliced, 0, 0, nullptr, &s, invert});
        return true;
    }

    static void replace(std::vector<u8>& bytes, u64 at, std::size_t erased, const std::vector<u8>& inserted) {
        const std::size_t tail = bytes.size() - at - erased;
        if (inserted.size() != erased) {
            if (inserted.size() > erased) bytes.resize(bytes.size() + (inserted.size() - erased));
            if (tail != 0) std::memmove(bytes.data() + at + inserted.size(), bytes.data() + at + erased, tail);
            if (inserted.size() < erased) bytes.resize(bytes.size() - (erased - inserted.size()));
            perf::counters().bytes_shifted += tail;
        }
        if (!inserted.empty()) std::memcpy(bytes.data() + at, inserted.data(), inserted.size());
    }

    bool roll_back() {
        for (auto step = done_.rbegin(); step != done_.rend(); ++step) {
            switch (step->did) {
            case Did::Inserted: body_.fields.erase(body_.fields.begin() + step->from); break;
            case Did::Erased:
                body_.fields.insert(body_.fields.begin() + step->from, std::move(erased_.back()));
                erased_.pop_back();
                break;
            case Did::Moved: rotate_field(step->to, step->from); break;
            case Did::Adjusted: add_words(*field(step->adjust->field_id), *step->adjust, !step->reverse); break;
            case Did::Spliced: {
                const FieldSplice&     s = *step->splice;
                const std::vector<u8>& now = step->reverse ? s.erased : s.inserted;
                replace(field(s.field_id)->bytes, s.at, now.size(), step->reverse ? s.inserted : s.erased);
                break;
            }
            }
        }
        done_.clear();
        return false;
    }

    OpaqueBody&                 body_;
    bool                        verify_;
    std::vector<Step>           done_;
    std::vector<OpaqueRawField> erased_;   // what each Erase took out, for a rollback
};

bool same_body(const OpaqueBody& a, const OpaqueBody& b) {
    return a.layout == b.layout && std::ranges::equal(a.fields, b.fields, [](const OpaqueRawField& x, const OpaqueRawField& y) {
               return x.id == y.id && x.kind == y.kind && x.bytes == y.bytes;
           });
}

}  // namespace

void DocumentEditor::edit_resource_fields(ResourceId id, const BodyPatch& patch, bool forward) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    Resource*   res = b.resource_mut(id);
    OpaqueBody* body = res != nullptr ? std::get_if<OpaqueBody>(&res->body) : nullptr;
    if (body == nullptr || !patch.native) {
        b.reject("DM.EDIT.NO_RESOURCE", "edit_resource_fields needs an opaque body and a native patch", {});
        return;
    }
    std::optional<OpaqueBody> before;
    if (b.verify) before = *body;
    if (!NativeEdit(*body, b.verify).run(patch, forward)) {
        ++b.native_refusals;
        b.reject("DM.EDIT.SPLICE_STALE",
                 "a native table edit does not match the table it rewrites, so the table was left unchanged", {});
        return;
    }
    if (before) {
        OpaqueBody probe = *body;
        if (!NativeEdit(probe, true).run(patch, !forward) || !same_body(probe, *before))
            b.reject("DM.EDIT.VERIFY", "a native table edit does not invert exactly", {});
    }
    b.touch(res->kind, res->name, true);
    if (b.index != nullptr && !patch.row_notes.empty()) b.index->note_rows(patch.row_notes, forward);
    b.record(res->kind == ResourceKind::PostProcessSettings ? DeltaKind::LookChanged : DeltaKind::ResourceChanged, {}, id);
}

void DocumentEditor::set_gamemode(GamemodeConfig config) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    b.doc->gamemode = std::move(config);
    b.record(DeltaKind::LevelChanged, {});
}

void DocumentEditor::set_level_facts(LevelFacts facts) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    b.doc->level = std::move(facts);
    b.record(DeltaKind::LevelChanged, {});
}

void DocumentEditor::set_export_name(std::string name) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    b.doc->export_name = std::move(name);
    b.record(DeltaKind::LevelChanged, {});
}

static bool script_const_before(const ScriptConstEdit& a, const ScriptConstEdit& b) {
    return std::tie(a.asset, a.node, a.port) < std::tie(b.asset, b.node, b.port);
}

void DocumentEditor::set_script_const_edit(ScriptConstEdit edit) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    std::vector<ScriptConstEdit>& rows = b.doc->script_const_edits;
    const auto at = std::lower_bound(rows.begin(), rows.end(), edit, script_const_before);
    if (at != rows.end() && !script_const_before(edit, *at)) *at = std::move(edit);
    else rows.insert(at, std::move(edit));
    b.record(DeltaKind::LevelChanged, {});
}

void DocumentEditor::clear_script_const_edit(u64 asset, std::string_view node, std::string_view port) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    std::vector<ScriptConstEdit>& rows = b.doc->script_const_edits;
    const auto at = std::find_if(rows.begin(), rows.end(), [&](const ScriptConstEdit& e) {
        return e.asset == asset && e.node == node && e.port == port;
    });
    if (at == rows.end()) return;
    rows.erase(at);
    b.record(DeltaKind::LevelChanged, {});
}

static bool canvas_edit_before(const CanvasFieldEdit& a, const CanvasFieldEdit& b) {
    return std::tie(a.asset, a.element, a.path) < std::tie(b.asset, b.element, b.path);
}

void DocumentEditor::set_canvas_edit(CanvasFieldEdit edit) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    std::vector<CanvasFieldEdit>& rows = b.doc->canvas_edits;
    const auto at = std::lower_bound(rows.begin(), rows.end(), edit, canvas_edit_before);
    if (at != rows.end() && !canvas_edit_before(edit, *at)) *at = std::move(edit);
    else rows.insert(at, std::move(edit));
    b.record(DeltaKind::LevelChanged, {});
}

void DocumentEditor::clear_canvas_edit(u64 asset, u64 element, std::string_view path) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    std::vector<CanvasFieldEdit>& rows = b.doc->canvas_edits;
    const auto at = std::find_if(rows.begin(), rows.end(), [&](const CanvasFieldEdit& e) {
        return e.asset == asset && e.element == element && e.path == path;
    });
    if (at == rows.end()) return;
    rows.erase(at);
    b.record(DeltaKind::LevelChanged, {});
}

void DocumentEditor::set_stock_graph_edits(u64 asset, std::vector<StockGraphEdit> ops) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    std::vector<StockGraphEdits>& rows = b.doc->stock_graph_edits;
    const auto at = std::lower_bound(rows.begin(), rows.end(), asset,
                                     [](const StockGraphEdits& row, u64 a) { return row.asset < a; });
    const bool present = at != rows.end() && at->asset == asset;
    if (ops.empty()) {
        if (present) rows.erase(at);
    } else if (present) {
        at->ops = std::move(ops);
    } else {
        rows.insert(at, StockGraphEdits{asset, std::move(ops)});
    }
    b.record(DeltaKind::LevelChanged, {});
}

void DocumentEditor::set_hidden_backdrop(std::vector<BackdropPiece> pieces) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    std::sort(pieces.begin(), pieces.end());
    pieces.erase(std::unique(pieces.begin(), pieces.end()), pieces.end());
    b.doc->hidden_backdrop = std::move(pieces);
    b.record(DeltaKind::LevelChanged, {});
}

void DocumentEditor::set_deleted_backdrop(std::vector<BackdropPiece> pieces) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    std::sort(pieces.begin(), pieces.end());
    pieces.erase(std::unique(pieces.begin(), pieces.end()), pieces.end());
    b.doc->deleted_backdrop = std::move(pieces);
    b.record(DeltaKind::LevelChanged, {});
}

void DocumentEditor::set_backdrop_materials(std::vector<BackdropMaterial> swaps) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    std::stable_sort(swaps.begin(), swaps.end(), [](const BackdropMaterial& x, const BackdropMaterial& y) { return x.piece < y.piece; });
    std::vector<BackdropMaterial> unique;
    for (BackdropMaterial& m : swaps) {
        if (!unique.empty() && unique.back().piece == m.piece) unique.back() = m;
        else unique.push_back(m);
    }
    b.doc->backdrop_materials = std::move(unique);
    b.record(DeltaKind::LevelChanged, {});
}

void DocumentEditor::set_backdrop_source(BackdropSource source) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    b.doc->backdrop_source = std::move(source);
    b.record(DeltaKind::LevelChanged, {});
}

void DocumentEditor::set_kept_bakes(std::vector<ActorNameHash> nodeids) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    std::sort(nodeids.begin(), nodeids.end());
    nodeids.erase(std::unique(nodeids.begin(), nodeids.end()), nodeids.end());
    b.doc->kept_bakes = std::move(nodeids);
    b.record(DeltaKind::LevelChanged, {});
}

void DocumentEditor::set_quest_overrides(QuestOverrides overrides) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    b.doc->quest_overrides = std::move(overrides);
    b.record(DeltaKind::LevelChanged, {});
}

void DocumentEditor::set_derived_marks(std::vector<DerivedMark> marks) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    b.doc->derived_marks = std::move(marks);
    b.record(DeltaKind::LevelChanged, {});
}

void DocumentEditor::set_feature_origins(std::vector<FeatureOrigin> origins) {
    const auto triple_less = [](const FeatureOrigin& a, const FeatureOrigin& b) {
        return std::tie(a.subject, a.key, a.gate) < std::tie(b.subject, b.key, b.gate);
    };
    std::stable_sort(origins.begin(), origins.end(), triple_less);
    std::vector<FeatureOrigin> unique;
    unique.reserve(origins.size());
    for (FeatureOrigin& row : origins) {
        if (!unique.empty() && !triple_less(unique.back(), row)) unique.back() = std::move(row);
        else unique.push_back(std::move(row));
    }
    CommandStack::Bound& b = CommandStack::bind(*this);
    b.doc->feature_origins = std::move(unique);
    b.record(DeltaKind::LevelChanged, {});
}

void DocumentEditor::set_damaged_feature_origins(std::vector<std::vector<u8>> sections) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    b.doc->damaged_feature_origins = std::move(sections);
    b.record(DeltaKind::LevelChanged, {});
}

void DocumentEditor::set_vis_zones(VisZoneModel model) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    b.doc->vis_zones = std::move(model);
    b.record(DeltaKind::LevelChanged, {});
}

void DocumentEditor::set_vis_rules_delta(std::span<const VisObjectRule> upserts,
                                         std::span<const ActorNameHash> removals) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    const std::vector<VisObjectRule>& rules = b.doc->vis_rules;
    std::vector<VisObjectRule> merged;
    merged.reserve(rules.size() + upserts.size());
    std::size_t r = 0, u = 0, d = 0;
    while (r < rules.size() || u < upserts.size()) {
        if (u < upserts.size() && (r == rules.size() || !(rules[r].actor < upserts[u].actor))) {
            if (r < rules.size() && rules[r].actor == upserts[u].actor) ++r;
            merged.push_back(upserts[u++]);
            continue;
        }
        while (d < removals.size() && removals[d] < rules[r].actor) ++d;
        if (d == removals.size() || removals[d] != rules[r].actor) merged.push_back(rules[r]);
        ++r;
    }
    b.doc->vis_rules = std::move(merged);
    b.record(DeltaKind::LevelChanged, {});
}

void DocumentEditor::set_actor_scene_rows(ActorId id, std::vector<ScenePropRow> rows) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    if (Actor* actor = b.actor_mut(id)) {
        actor->scene_rows = std::move(rows);
        b.record(DeltaKind::ComponentChanged, id);
    } else {
        b.reject("DM.EDIT.NO_ACTOR", "set_actor_scene_rows on an unknown actor", {});
    }
}

void DocumentEditor::set_actor_scene_node(ActorId id, std::optional<SceneNode> node) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    if (Actor* actor = b.actor_mut(id)) {
        actor->scene_node = std::move(node);
        b.record(DeltaKind::ComponentChanged, id);
    } else {
        b.reject("DM.EDIT.NO_ACTOR", "set_actor_scene_node on an unknown actor", {});
    }
}

// ★ D-26's `DocumentEditor::set_level_name` IS NOT DEFINED HERE, and cannot be.
//   It must mint a LevelToken; the only mint is `IdentityFactory`, which layers.txt places in
//   `persistence`; and `persistence -> document-model` already exists, so `document-model ->
//   persistence` would close a cycle. The member is therefore defined in `src/persistence/`, beside
//   the mint it needs — legal because a member function may be defined in any translation unit, and
//   correct because it keeps the mint unreachable from every module the identity firewall excludes.
//   `linkprobe-document-model` stays green: nothing in this module calls it.

void DocumentEditor::set_parent_token(LevelToken token) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    b.doc->identity.parent = token;
    b.record(DeltaKind::LevelChanged, {});
}

const Actor* DocumentEditor::actor(ActorId id) const noexcept {
    const CommandStack::Bound& b = CommandStack::bind(*this);
    if (b.index != nullptr) {
        const std::optional<std::size_t> at = b.index->position(id);
        return at ? &b.doc->actors[*at] : nullptr;
    }
    return find_actor(*b.doc, id);
}

const Resource* DocumentEditor::resource(ResourceId id) const noexcept {
    return find_resource(*CommandStack::bind(*this).doc, id);
}

std::size_t DocumentEditor::actor_count() const noexcept {
    return CommandStack::bind(*this).doc->actors.size();
}

std::size_t DocumentEditor::resource_count() const noexcept {
    return CommandStack::bind(*this).doc->resources.size();
}

const LevelFacts& DocumentEditor::level_facts() const noexcept {
    return CommandStack::bind(*this).doc->level;
}

namespace {
void insert_light(std::vector<SceneLight>& lights, SceneLight light, std::size_t position) {
    lights.insert(lights.begin() + static_cast<std::ptrdiff_t>(std::min(position, lights.size())), std::move(light));
}
}  // namespace

LightId DocumentEditor::create_light(std::size_t position) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    const LightId id{b.next_light++};
    SceneLight light;
    light.id = id;
    insert_light(b.doc->lights, std::move(light), position);
    b.record(DeltaKind::LightChanged, {}, {}, id);
    return id;
}

void DocumentEditor::restore_light(LightId id, std::size_t position) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    if (id == LightId{0}) {
        b.reject("DM.EDIT.NO_LIGHT", "restore_light needs the id the light had; 0 is never issued", {});
        return;
    }
    if (b.light_mut(id) != nullptr) {
        b.reject("DM.EDIT.LIGHT_LIVE", "restore_light on an id that is still in the document", {});
        return;
    }
    b.next_light = std::max(b.next_light, static_cast<u32>(id) + 1);
    SceneLight light;
    light.id = id;
    insert_light(b.doc->lights, std::move(light), position);
    b.record(DeltaKind::LightChanged, {}, {}, id);
}

void DocumentEditor::remove_light(LightId id) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    auto& lights = b.doc->lights;
    const auto it = std::find_if(lights.begin(), lights.end(), [id](const SceneLight& l) { return l.id == id; });
    if (it == lights.end()) {
        b.reject("DM.EDIT.NO_LIGHT", "remove_light on an id this document does not contain", {});
        return;
    }
    lights.erase(it);
    b.record(DeltaKind::LightChanged, {}, {}, id);
}

namespace {
// The binding type is private to CommandStack, so it is deduced here, never named.
template <class Binding, class Write>
void write_light(Binding& b, LightId id, const char* what, Write write) {
    if (SceneLight* light = b.light_mut(id)) {
        write(*light);
        b.record(DeltaKind::LightChanged, {}, {}, id);
    } else {
        b.reject("DM.EDIT.NO_LIGHT", std::string(what) + " on a light this document does not contain", {});
    }
}
}  // namespace

void DocumentEditor::set_light_name(LightId id, std::string name) {
    write_light(CommandStack::bind(*this), id, "set_light_name", [&](SceneLight& l) { l.name = std::move(name); });
}

void DocumentEditor::set_light_pose(LightId id, const Trs& pose) {
    write_light(CommandStack::bind(*this), id, "set_light_pose", [&](SceneLight& l) { l.pose = pose; });
}

void DocumentEditor::set_light_attachment(LightId id, std::optional<ActorId> owner) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    if (owner && b.actor_mut(*owner) == nullptr) {
        b.reject("DM.EDIT.NO_ACTOR", "set_light_attachment to an actor this document does not contain", {});
        return;
    }
    write_light(b, id, "set_light_attachment", [&](SceneLight& l) { l.attached_to = owner; });
}

void DocumentEditor::set_light_baked(LightId id, bool baked) {
    write_light(CommandStack::bind(*this), id, "set_light_baked", [&](SceneLight& l) { l.baked = baked; });
}

void DocumentEditor::set_light_row(LightId id, const std::array<u8, kSceneLightRowBytes>& row) {
    write_light(CommandStack::bind(*this), id, "set_light_row", [&](SceneLight& l) { l.row = row; });
}

const SceneLight* DocumentEditor::light(LightId id) const noexcept {
    for (const SceneLight& l : CommandStack::bind(*this).doc->lights) {
        if (l.id == id) return &l;
    }
    return nullptr;
}

std::optional<std::size_t> DocumentEditor::light_index(LightId id) const noexcept {
    const auto& lights = CommandStack::bind(*this).doc->lights;
    for (std::size_t i = 0; i < lights.size(); ++i) {
        if (lights[i].id == id) return i;
    }
    return std::nullopt;
}

std::size_t DocumentEditor::light_count() const noexcept {
    return CommandStack::bind(*this).doc->lights.size();
}

// ─────────────────────────────────────────────────────────────────────────────
// CommandStack
// ─────────────────────────────────────────────────────────────────────────────
namespace {

u32 shifted_up(u32 value, const std::vector<u32>& taken) noexcept {
    for (u32 slot : taken) {
        if (slot > value) break;
        ++value;
    }
    return value;
}

u32 shifted_down(u32 value, const std::vector<u32>& freed) noexcept {
    return value - static_cast<u32>(std::lower_bound(freed.begin(), freed.end(), value) - freed.begin());
}

CommandStack::ResourceKey g_rows_resource{};
bool                      g_emit_slot_shifts = true;
std::atomic<u64>          g_next_stack_serial{1};

struct LiveIndexes {
    std::mutex                                           mutex;
    std::unordered_map<const Document*, DocIndex*>       by_doc;
    std::unordered_map<const Document*, const CommandStack*> stacks;   // the owner of each by_doc entry
};
LiveIndexes& live_indexes() {
    static LiveIndexes& live = *new LiveIndexes;   // never destroyed: stacks held by globals release into it during static teardown
    return live;
}

// Every live stack, in construction order, for id_name's document names (foundation/document_names.hpp). A
// document is read only on the thread that last edited it, and only under this mutex, so a lookup never races an
// edit and a closed document is never read.
struct NamingStack {
    CommandStack*   stack;
    const Document* doc;
    std::thread::id editor;
};
struct NamingStacks {
    std::mutex                                    mutex;
    std::vector<NamingStack>                      stacks;
    const Actor* (*find)(CommandStack&, ActorNameHash) = nullptr;   // the facade's own O(1) nodeid lookup
};
NamingStacks& naming_stacks() {
    static NamingStacks& stacks = *new NamingStacks;   // never destroyed, as live_indexes
    return stacks;
}
thread_local CommandStack* t_editing = nullptr;   // the stack running a command on this thread names first

// The stack running a command on this thread names first, and that thread becomes the one that reads its document.
class EditingScope {
public:
    explicit EditingScope(CommandStack* stack) : outer_(t_editing) {
        t_editing = stack;
        NamingStacks&         n = naming_stacks();
        const std::lock_guard lock(n.mutex);
        for (NamingStack& s : n.stacks)
            if (s.stack == stack) s.editor = std::this_thread::get_id();
    }
    ~EditingScope() { t_editing = outer_; }
    EditingScope(const EditingScope&)            = delete;
    EditingScope& operator=(const EditingScope&) = delete;

private:
    CommandStack* outer_;
};

template <class Visit>
void visit_naming_stacks(NamingStacks& n, Visit&& visit) {   // caller holds n.mutex; editing stack first
    const std::thread::id self = std::this_thread::get_id();
    for (NamingStack& s : n.stacks)
        if (s.stack == t_editing && visit(s)) return;
    for (NamingStack& s : n.stacks)
        if (s.stack != t_editing && s.editor == self && visit(s)) return;
}

std::optional<std::string> live_actor_name(u64 id) {
    NamingStacks&              n = naming_stacks();
    const std::lock_guard      lock(n.mutex);
    std::optional<std::string> name;
    visit_naming_stacks(n, [&](NamingStack& s) {
        const Actor* actor = n.find(*s.stack, static_cast<ActorNameHash>(id));
        if (actor == nullptr || actor->name.empty()) return false;
        name = actor->name;
        return true;
    });
    return name;
}

std::vector<std::pair<u64, std::string>> actor_name_rows() {
    NamingStacks&                            n = naming_stacks();
    const std::lock_guard                    lock(n.mutex);
    std::vector<std::pair<u64, std::string>> rows;
    visit_naming_stacks(n, [&](NamingStack& s) {
        for (const Actor& actor : s.doc->actors)
            if (!actor.name.empty()) rows.emplace_back(static_cast<u64>(actor.nodeid), actor.name);
        return false;
    });
    return rows;
}

}  // namespace

void set_emit_slot_shifts(bool on) noexcept { g_emit_slot_shifts = on; }
bool emit_slot_shifts() noexcept { return g_emit_slot_shifts; }

void CommandStack::set_rows_resource(ResourceKey key) noexcept { g_rows_resource = key; }

const DocIndex* CommandStack::synced_index(DocumentEditor& editor) {
    Bound& b = bind(editor);
    if (b.index == nullptr) return nullptr;
    b.index->sync(*b.doc);
    return b.index;
}

const DocIndex* synced_live_index(const Document& doc) {
    DocIndex* live = nullptr;
    {
        LiveIndexes&          l = live_indexes();
        const std::lock_guard lock(l.mutex);
        if (const auto it = l.by_doc.find(&doc); it != l.by_doc.end()) live = it->second;
    }
    if (live != nullptr) live->sync(doc);
    return live;
}

std::optional<LiveGeneration> live_resource_generation(const Document& doc, CommandStack::ResourceKey key) {
    LiveIndexes&          l = live_indexes();
    const std::lock_guard lock(l.mutex);
    const auto            it = l.stacks.find(&doc);
    if (it == l.stacks.end()) return std::nullopt;
    return LiveGeneration{it->second->serial(), it->second->resource_generation(key)};
}

const DocIndex& synced_index_of(const Document& doc) {
    const DocIndex* live = synced_live_index(doc);
    return live != nullptr ? *live : index_of(doc);
}

void CommandStack::LiveIndexRelease::operator()(DocIndex* index) const noexcept {
    if (doc != nullptr) {
        // A newer stack on the same document (a reopen into the same object) may have registered its own index.
        LiveIndexes&          l = live_indexes();
        const std::lock_guard lock(l.mutex);
        if (const auto it = l.by_doc.find(doc); it != l.by_doc.end() && it->second == index) {
            l.by_doc.erase(it);
            l.stacks.erase(doc);
            set_live_index(*doc, nullptr);
        }
    }
    delete index;
}

void CommandStack::attach_index() {
    if (bound_.index != nullptr || !live_index_enabled_) return;
    const DocIndex::RowReader reader = doc_index_row_reader();
    if (reader == nullptr) return;
    live_index_ = std::unique_ptr<DocIndex, LiveIndexRelease>(new DocIndex(DocIndex::build(*bound_.doc, reader)),
                                                              LiveIndexRelease{bound_.doc});
    bound_.index = live_index_.get();
    bound_.rows_resource = g_rows_resource;
    set_live_index(*bound_.doc, bound_.index);
    LiveIndexes&          l = live_indexes();
    const std::lock_guard lock(l.mutex);
    l.by_doc[bound_.doc] = bound_.index;
    l.stacks[bound_.doc] = this;
}

void CommandStack::settle_index() {
    if (bound_.index == nullptr) return;
    bound_.index->sync(*bound_.doc);
    const DocIndex::RowReader reader = doc_index_row_reader();
    if (!bound_.verify || reader == nullptr) return;
    // The oracle's build is verify-mode work, not the op's: it is not counted.
    const u64      rebuilds = perf::counters().index_rebuilds;
    const DocIndex fresh = DocIndex::build(*bound_.doc, reader);
    perf::counters().index_rebuilds = rebuilds;
    if (!(*bound_.index == fresh)) {
        bound_.reject("DM.EDIT.INDEX_DRIFT", "the document index no longer matches the document it indexes", {});
    }
}

void DocumentEditor::shift_slots(const SlotShift& shift) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    if (b.index == nullptr) {
        b.reject("DM.EDIT.NO_INDEX", "shift_slots needs the bound document index", {});
        return;
    }
    if (shift.moved.empty()) return;
    b.index->sync(*b.doc);
    const FieldId                  slot_field = doc_index_keys().slots.slot_field;
    const std::span<const SlotRef> refs = shift.actor_slot ? b.index->actor_slots_from(shift.first_affected)
                                                           : b.index->slots_from(shift.system, shift.first_affected);
    for (const SlotRef& ref : refs) {
        const std::optional<std::size_t> at = b.index->position(ref.actor);
        if (!at) continue;   // left in this command
        ComponentInstance& comp = b.doc->actors[*at].components[ref.component];
        for (auto& [field, value] : comp.fields) {
            if (field != slot_field) continue;
            if (u32* slot = std::get_if<u32>(&value.v)) {
                *slot = shift.up ? shifted_up(*slot, shift.moved) : shifted_down(*slot, shift.moved);
                ++perf::counters().slots_shifted;
            }
            break;
        }
    }
    b.index->apply_shift(shift);
    b.record(DeltaKind::SlotsShifted, ActorId{0});
    if (!b.deltas.empty() && b.deltas.back().kind == DeltaKind::SlotsShifted && b.deltas.back().shift == nullptr) {
        b.deltas.back().shift = std::make_shared<const SlotShift>(shift);
    }
}

CommandStack::CommandStack(Document& doc) : bound_(doc) {
    serial_ = g_next_stack_serial++;
    u32 max_actor = 0;
    for (const Actor& a : doc.actors) max_actor = std::max(max_actor, static_cast<u32>(a.id));
    u32 max_resource = 0;
    for (const Resource& r : doc.resources) {
        max_resource = std::max(max_resource, static_cast<u32>(r.id));
    }
    u32 max_light = 0;
    for (const SceneLight& l : doc.lights) max_light = std::max(max_light, static_cast<u32>(l.id));
    bound_.next_actor = max_actor + 1;
    bound_.next_resource = max_resource + 1;
    bound_.next_light = max_light + 1;
    NamingStacks& n = naming_stacks();
    {
        const std::lock_guard lock(n.mutex);
        n.find = [](CommandStack& stack, ActorNameHash nodeid) { return stack.bound_.actor_by_nodeid(nodeid); };
        n.stacks.push_back({this, &doc, std::this_thread::get_id()});
    }
    foundation::set_document_name_provider({&live_actor_name, &actor_name_rows});
}

CommandStack::~CommandStack() {
    NamingStacks&         n = naming_stacks();
    const std::lock_guard lock(n.mutex);
    std::erase_if(n.stacks, [this](const NamingStack& s) { return s.stack == this; });
}

DocumentEditor& CommandStack::editor() noexcept { return bound_; }

void CommandStack::apply(std::unique_ptr<Command> command) {
    if (!command) return;
    const EditingScope   editing(this);
    std::vector<GenLink> links;
    struct Recording {
        Bound& b;
        ~Recording() { b.recording = nullptr; }
    } recording{bound_};
    attach_index();
    bound_.recording = &links;
    command->apply(bound_);
    bound_.recording = nullptr;
    for (GenLink& link : links) link.after = resource_generation(link.key);
    push(std::move(command), std::move(links));
    settle_index();
}

void CommandStack::push_applied(std::unique_ptr<Command> command) {
    if (!command) return;
    std::vector<GenLink> links;
    if (auto rebound = rebound_links_.extract(command.get())) links = std::move(rebound.mapped());
    push(std::move(command), std::move(links));
    attach_index();
    settle_index();
}

void CommandStack::push(std::unique_ptr<Command> command, std::vector<GenLink> links) {
    for (const Group& group : redo_) forget(group);
    redo_.clear();
    if (links.empty()) links_.erase(command.get());
    else links_[command.get()] = std::move(links);
    const CommandId key = command->coalesce_key();
    if (joins_open_group(key)) {
        undo_.back().push_back(std::move(command));
        return;
    }
    Group group;
    group.push_back(std::move(command));
    undo_.push_back(std::move(group));
    open_key_ = key;
}

u64 CommandStack::resource_generation(ResourceKey key) const noexcept {
    const auto it = bound_.gens.find(key);
    return it != bound_.gens.end() ? it->second : 0;
}

u64 CommandStack::mint_generation() noexcept { return bound_.next_gen++; }

void CommandStack::set_rebound_generations(const Command* command, std::vector<GenLink> links) {
    if (command != nullptr) rebound_links_[command] = std::move(links);
}

// Walks the group's token chain without running it: undo newest-first wants each checked key at the
// command's `after`, redo oldest-first wants it at `before`.
bool CommandStack::links_hold(const Group& group, bool backward) const {
    if (backward && perf::mutant("no_token_check")) return true;
    if (group.size() > 1 && perf::mutant("no_group_prevalidate")) return true;
    std::vector<std::pair<ResourceKey, u64>> expected;
    const auto current = [&](const ResourceKey& key) -> u64& {
        for (auto& [k, gen] : expected)
            if (k == key) return gen;
        expected.emplace_back(key, resource_generation(key));
        return expected.back().second;
    };
    const auto holds = [&](const Command& command) {
        const auto found = links_.find(&command);
        if (found == links_.end()) return true;
        for (const GenLink& link : found->second) {
            u64& gen = current(link.key);
            if (link.checked && gen != (backward ? link.after : link.before)) return false;
            gen = backward ? link.before : link.after;
        }
        return true;
    };
    if (backward) {
        for (auto it = group.rbegin(); it != group.rend(); ++it)
            if (!holds(**it)) return false;
        return true;
    }
    for (const auto& command : group)
        if (!holds(*command)) return false;
    return true;
}

void CommandStack::restore_generations(const Command& command, bool applied) {
    const auto found = links_.find(&command);
    if (found == links_.end()) return;
    for (const GenLink& link : found->second) bound_.gens[link.key] = applied ? link.after : link.before;
}

void CommandStack::forget(const Group& group) noexcept {
    for (const auto& command : group) links_.erase(command.get());
}

void CommandStack::seal() noexcept { open_key_ = CommandId{0}; }

bool CommandStack::joins_open_group(CommandId key) const noexcept {
    return key != CommandId{0} && key == open_key_ && !undo_.empty();
}

bool CommandStack::undo() {
    if (undo_.empty()) return false;
    const EditingScope editing(this);
    Group& group = undo_.back();
    if (!links_hold(group, true)) {
        bound_.reject("DM.EDIT.HISTORY_STALE",
                      "a table this undo step rewrites was changed outside the history, so the step was refused and "
                      "nothing changed", {});
        return false;
    }
    for (std::size_t k = group.size(); k-- > 0;) {
        const u64 refusals = bound_.native_refusals;
        group[k]->revert(bound_);
        if (bound_.native_refusals != refusals) {
            // The pre-walk passed, so this is a bug: put back what this step already undid and refuse it.
            for (std::size_t j = k + 1; j < group.size(); ++j) {
                group[j]->apply(bound_);
                restore_generations(*group[j], true);
            }
            bound_.reject("DM.EDIT.HISTORY_STALE", "a table edit inside this undo step did not match; the step was refused", {});
            open_key_ = CommandId{0};
            return false;
        }
        restore_generations(*group[k], false);
    }
    redo_.push_back(std::move(group));
    undo_.pop_back();
    open_key_ = CommandId{0};
    settle_index();
    return true;
}

bool CommandStack::redo() {
    if (redo_.empty()) return false;
    const EditingScope editing(this);
    Group& group = redo_.back();
    if (!links_hold(group, false)) {
        bound_.reject("DM.EDIT.HISTORY_STALE",
                      "a table this redo step rewrites was changed outside the history, so the step was refused and "
                      "nothing changed", {});
        return false;
    }
    for (std::size_t k = 0; k < group.size(); ++k) {
        const u64 refusals = bound_.native_refusals;
        group[k]->apply(bound_);
        if (bound_.native_refusals != refusals) {
            for (std::size_t j = k; j-- > 0;) {
                group[j]->revert(bound_);
                restore_generations(*group[j], false);
            }
            bound_.reject("DM.EDIT.HISTORY_STALE", "a table edit inside this redo step did not match; the step was refused", {});
            open_key_ = CommandId{0};
            return false;
        }
        restore_generations(*group[k], true);
    }
    undo_.push_back(std::move(group));
    redo_.pop_back();
    open_key_ = CommandId{0};
    settle_index();
    return true;
}

bool CommandStack::drop_last(std::size_t keep_depth) {
    if (undo_.size() <= keep_depth) return false;
    Group& group = undo_.back();
    if (!group.empty()) {
        group.back()->revert(bound_);
        restore_generations(*group.back(), false);
        links_.erase(group.back().get());
        group.pop_back();
    }
    if (group.empty()) undo_.pop_back();
    open_key_ = CommandId{0};
    settle_index();
    return true;
}

void CommandStack::discard_redo() noexcept {
    for (const Group& group : redo_) forget(group);
    redo_.clear();
}

CommandStack::RedoBranch CommandStack::take_redo() noexcept { return std::exchange(redo_, {}); }

void CommandStack::restore_redo(RedoBranch branch) noexcept { redo_ = std::move(branch); }

void CommandStack::continue_ids_from(const CommandStack& live) noexcept {
    bound_.next_actor = std::max(bound_.next_actor, live.bound_.next_actor);
    bound_.next_resource = std::max(bound_.next_resource, live.bound_.next_resource);
    bound_.next_light = std::max(bound_.next_light, live.bound_.next_light);
}

void CommandStack::continue_ids_from(const Document& live) noexcept {
    LiveIndexes&          l = live_indexes();
    const std::lock_guard lock(l.mutex);
    if (const auto it = l.stacks.find(&live); it != l.stacks.end() && it->second != this) continue_ids_from(*it->second);
}

std::size_t CommandStack::undo_depth() const noexcept { return undo_.size(); }
std::size_t CommandStack::redo_depth() const noexcept { return redo_.size(); }

std::size_t CommandStack::undo_bytes() const noexcept {
    std::size_t total = 0;
    for (const Group& group : undo_) {
        for (const auto& command : group) total += command->approx_bytes();
    }
    return total;
}

void CommandStack::run_bulk(BulkTransaction& transaction, std::chrono::milliseconds slice) {
    const EditingScope editing(this);
    attach_index();
    while (transaction.step(bound_, slice)) {
    }
    settle_index();
}

std::vector<SceneDelta> CommandStack::take_deltas() {
    bound_.added_in_batch.clear();
    return std::exchange(bound_.deltas, {});
}

std::span<const Diagnostic> CommandStack::diagnostics() const& noexcept { return bound_.diags; }
void CommandStack::clear_diagnostics() noexcept { bound_.diags.clear(); }

std::string unique_instance_name(const Actor& actor, CsNameHash system, std::string_view base) {
    std::string candidate(base);
    for (u32 suffix = 1;; ++suffix) {
        const auto name = static_cast<Symbol64>(static_cast<u64>(rad_hash(candidate)));
        if (find_component(actor, system, name) == nullptr) return candidate;
        candidate.assign(base);
        candidate += '_';
        candidate += std::to_string(suffix);
    }
}

}  // namespace echo::model

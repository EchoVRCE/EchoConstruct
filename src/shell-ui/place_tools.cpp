#include <ui/place_tools.hpp>

#include <echo/persistence/minted_name.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/document-model/nested_edit.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/persistence/project.hpp>
#include <ui/script_instances.hpp>
#include <ui/object_names.hpp>

#include <algorithm>
#include <utility>
#include <vector>

namespace echo::ui {

namespace {

bool g_without_box = false;
bool g_stock_events = false;
bool g_keep_stock_destination = false;
constexpr u64 kNoEvent = ~0ull;   // the engine posts nothing for event ~0

bool is_actor_row(const model::ComponentInstance& c) {
    return c.system == codecs::actor_extras_system() && c.instance_name == codecs::actor_extras_instance_name();
}

// A transform an empty object can keep: it hangs off no other transform and points at no model.
bool is_free_transform(const model::ComponentInstance& c) {
    static const CsNameHash transform = codecs::system_of_type("CTransformCRWin10");
    if (c.system != transform) return false;
    for (const char* leaf : {"parentxf_nodeid", "model_nodeid"}) {
        const std::optional<FieldId> id = codecs::record_field_id(transform, leaf);
        const auto held = id ? std::ranges::find_if(c.fields, [&](const auto& f) { return f.first == *id; }) : c.fields.end();
        const Symbol64* value = held != c.fields.end() ? std::get_if<Symbol64>(&held->second.v) : nullptr;
        if (value == nullptr || static_cast<u64>(*value) != ~0ull) return false;
    }
    return true;
}

bool is_transform(const model::ComponentInstance& c) {
    static const CsNameHash transform = codecs::system_of_type("CTransformCRWin10");
    return c.system == transform;
}

// The components add_event_volume hosts on a placed_actor_template object.
bool is_placed_component(const model::ComponentInstance& c) {
    static const std::vector<CsNameHash> placed = [] {
        std::vector<CsNameHash> systems;
        for (const char* type : {"CEventCRWin10", "CAmbientSoundCRWin10", "CSoundCRWin10", "CParticleEffectCRWin10"})
            systems.push_back(codecs::system_of_type(type));
        return systems;
    }();
    return std::ranges::find(placed, c.system) != placed.end();
}

Diagnostic refusal(std::string code, std::string message) {
    return {Severity::Blocking, std::move(code), std::move(message), {}, {}};
}

Result<persist::ActorTemplate> template_from_barest(const model::Document& doc, std::string name, bool with_transform) {
    const model::Actor* barest = nullptr;
    for (const model::Actor& a : doc.actors) {
        if (std::ranges::none_of(a.components, is_actor_row)) continue;
        if (with_transform && std::ranges::none_of(a.components, is_free_transform)) continue;
        if (barest == nullptr || a.components.size() < barest->components.size()) barest = &a;
    }
    if (barest == nullptr) {
        return std::vector<Diagnostic>{refusal("UI.PLACE.NO_DONOR",
                                               std::string("No object to copy a blank object's stock ") +
                                                   (with_transform ? "actor and transform rows" : "row") +
                                                   " from: this level has none, and no stock level in the extracted game files "
                                                   "could be read. Check the game folder in Settings > Game, or add any object to "
                                                   "the level first.")};
    }
    Result<persist::ActorTemplate> copy = persist::template_from_actor(doc, barest->id);
    if (!copy.has_value()) return copy;
    bool transform_kept = !with_transform;
    std::erase_if(copy.value().components, [&](const model::ComponentInstance& c) {
        if (is_actor_row(c)) return false;
        if (transform_kept || !is_free_transform(c)) return true;
        transform_kept = true;
        return false;
    });
    copy.value().closure = nullptr;   // the donor's model resources are not wanted by an empty object
    copy.value().name = std::move(name);
    return copy;
}

}  // namespace

void set_trigger_volume_without_box_for_test(bool on) noexcept { g_without_box = on; }
void set_trigger_volume_stock_events_for_test(bool on) noexcept { g_stock_events = on; }
void set_orb_keeps_stock_destination_for_test(bool on) noexcept { g_keep_stock_destination = on; }

Result<persist::ActorTemplate> bare_actor_template(const model::Document& doc, std::string name) {
    return template_from_barest(doc, std::move(name), false);
}

Result<persist::ActorTemplate> placed_actor_template(const model::Document& doc, std::string name) {
    return template_from_barest(doc, std::move(name), true);
}

std::vector<ActorId> placed_objects_needing_repair(const model::Document& doc) {
    std::vector<ActorId> out;
    for (const model::Actor& a : doc.actors) {
        if (std::ranges::any_of(a.components, is_actor_row) && std::ranges::none_of(a.components, is_transform)
            && std::ranges::any_of(a.components, is_placed_component))
            out.push_back(a.id);
    }
    return out;
}

Result<std::vector<persist::AuthoredCommand>> author_placed_object_repair(const model::Document& doc, ActorId id,
                                                                          const persist::ActorTemplate& placed) {
    const std::string label = "Repair an object saved by an older editor";
    const model::Actor* actor = model::find_actor(doc, id);
    if (actor == nullptr) return std::vector<Diagnostic>{refusal("E1.EDIT.NO_ACTOR", "The object is no longer in the level.")};
    if (std::ranges::none_of(placed.components, is_free_transform)) {
        return std::vector<Diagnostic>{refusal("UI.PLACE.NO_DONOR", "The blank object to copy a transform from has none.")};
    }
    std::vector<persist::AuthoredCommand> steps;
    if (std::ranges::none_of(actor->components, is_transform) && !perf::mutant("placed-repair-no-transform")) {
        // The rows author_add gives a new object from the same template, re-keyed and slotted the same way.
        static const CsNameHash transform = codecs::system_of_type("CTransformCRWin10");
        Result<persist::AuthoredCommand> added = persist::author_add_rows(doc, id, placed, std::span(&transform, 1), label);
        if (!added.has_value()) return std::vector<Diagnostic>(added.diagnostics().begin(), added.diagnostics().end());
        steps.push_back(std::move(added.value()));
    }
    for (const model::ComponentInstance& c : actor->components) {
        const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(c.system);
        const std::optional<u32> flags = emitter != nullptr ? codecs::stock_component_flags(emitter->type_name) : std::nullopt;
        const std::optional<FieldId> field = flags ? codecs::record_field_id(c.system, "component_flags") : std::nullopt;
        if (!field) continue;
        const auto held = std::ranges::find_if(c.fields, [&](const auto& f) { return f.first == *field; });
        const u32* now = held != c.fields.end() ? std::get_if<u32>(&held->second.v) : nullptr;
        if (now == nullptr || *now != 0) continue;
        Result<persist::AuthoredCommand> flagged = persist::author_set_field(
            id, actor->nodeid, c.system, c.instance_name, *field, model::FieldValue{registry::ValueKind::U32, *flags}, held->second, label);
        if (!flagged.has_value()) return std::vector<Diagnostic>(flagged.diagnostics().begin(), flagged.diagnostics().end());
        steps.push_back(std::move(flagged.value()));
    }
    return steps;
}

Result<model::ComponentInstance> trigger_volume_component() {
    const CsNameHash system = codecs::system_of_type("CEventCRWin10");
    const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(system);
    if (emitter == nullptr) {
        return std::vector<Diagnostic>{refusal("UI.PLACE.NO_EVENT_CR", "This editor build cannot write trigger volumes (no CEventCR layout).")};
    }
    model::ComponentInstance init;
    init.system = system;
    init.fields = codecs::default_record_fields(*emitter);
    for (const char* leaf : {"enterevent", "exitevent"}) {
        if (g_stock_events) break;
        const std::optional<FieldId> id = codecs::record_field_id(system, leaf);
        const auto held = id ? std::ranges::find_if(init.fields, [&](const auto& f) { return f.first == *id; }) : init.fields.end();
        if (held == init.fields.end()) {
            return std::vector<Diagnostic>{refusal("UI.PLACE.NO_EVENT_CR", "This editor build's CEventCR layout has no enter/exit event.")};
        }
        held->second.v = Symbol64{kNoEvent};
    }
    if (g_without_box) return init;

    model::FieldValue centre, orientation, half;
    centre.kind = registry::ValueKind::Vec3;
    centre.v = Vec3{0.f, 0.f, 0.f};
    orientation.kind = registry::ValueKind::Quat;
    orientation.v = Quat{0.f, 0.f, 0.f, 1.f};
    half.kind = registry::ValueKind::Vec3;
    half.v = kTriggerVolumeHalf;
    model::NestedRow box;
    box.leaves = {{"Position", centre}, {"Orientation", orientation}, {"HalfSize", half}};
    model::NestedTable boxes;
    boxes.name = "boxes";
    boxes.rows.push_back(std::move(box));
    return model::write_nested(init, boxes);
}

std::optional<OrbDestination> orb_destination(const model::Document& doc, ActorId orb) {
    for (const script::ScriptInstanceView& view : script::script_instances(doc, orb)) {
        if (view.asset != kSpawnOrbScript) continue;
        for (const script::ScriptParam& p : view.params) {
            const auto* ref = std::get_if<script::ActorRefValue>(&p.value);
            if (ref != nullptr && p.source == script::ScriptParam::Source::Row && p.table == script::ScriptTable::Actor) {
                return OrbDestination{view.instance, script::key_of(p), ref->actor_name, ref->actor_type};
            }
        }
    }
    return std::nullopt;
}

Result<TeleportParts> teleport_parts(const model::Document& doc) {
    const auto refused = [](std::span<const Diagnostic> d) { return std::vector<Diagnostic>(d.begin(), d.end()); };
    for (const model::Actor& a : doc.actors) {
        const std::optional<OrbDestination> dest = orb_destination(doc, a.id);
        if (!dest) continue;
        const auto locator = std::ranges::find_if(doc.actors, [&](const model::Actor& l) { return static_cast<u64>(l.nodeid) == dest->target; });
        if (locator == doc.actors.end()) continue;
        Result<persist::ActorTemplate> orb = persist::template_from_actor(doc, a.id);
        if (!orb.has_value()) return refused(orb.diagnostics());
        Result<persist::ActorTemplate> spot = persist::template_from_actor(doc, locator->id);
        if (!spot.has_value()) return refused(spot.diagnostics());
        orb.value().name = "teleport";
        spot.value().name = "teleport_destination";
        return TeleportParts{std::move(orb.value()), std::move(spot.value())};
    }
    return std::vector<Diagnostic>{refusal("UI.PLACE.NO_ORB",
                                           "No spawn orb to copy a teleport from: this level has none, and no stock level in "
                                           "the extracted game files has one either. Check the game folder in Settings > Game, "
                                           "then place the teleport again.")};
}

Result<persist::AuthoredCommand> author_orb_destination(const model::Document& doc, ActorId orb, u64 locator) {
    const std::optional<OrbDestination> dest = orb_destination(doc, orb);
    if (!dest) {
        const model::Actor* actor = model::find_actor(doc, orb);
        const std::string name = actor == nullptr || actor->name.empty() ? std::string("This object") : "'" + shown_object_name(*actor) + "'";
        return std::vector<Diagnostic>{refusal("UI.PLACE.NO_ORB", name + " runs no spawn orb script with a destination. Pick the "
                                                                         "teleport's orb, then set its destination.")};
    }
    const script::ActorRefValue value{g_keep_stock_destination ? dest->target : locator, dest->target_type};
    return script::author_set_param(doc, orb, dest->instance, dest->param, value);
}

}  // namespace echo::ui

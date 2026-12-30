#include <echo/codecs/model_rest.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/document-model/nested_access.hpp>
#include <echo/foundation/work_counters.hpp>

#include <algorithm>
#include <cstdlib>
#include <iterator>
#include <unordered_map>
#include <variant>

namespace echo::codecs {
namespace {

struct ScriptModelShowRow {
    u64 script;
    u8  reach;   // ScriptModelReach
};
constexpr ScriptModelShowRow kModelShowRows[] = {
#include "script_model_show.inc"
};

struct ShownActorVariable {
    u64 script;
    u64 variable;
    auto operator<=>(const ShownActorVariable&) const = default;
};
constexpr ShownActorVariable kShownActorVariables[] = {
#include "script_model_show_actors.inc"
};

u64 u64_of(const model::FieldValue* value) {
    if (value == nullptr) return 0;
    if (const auto* n = std::get_if<u64>(&value->v)) return *n;
    if (const auto* s = std::get_if<Symbol64>(&value->v)) return static_cast<u64>(*s);
    return 0;
}

bool has_system(const model::Actor& actor, CsNameHash system) {
    return std::any_of(actor.components.begin(), actor.components.end(),
                       [&](const model::ComponentInstance& c) { return c.system == system; });
}

// canvas_bind_tests' and rest_visibility_tests' must-fail: a script on an ancestor no longer owns a button.
bool ancestors_ignored_by_mutant() {
    std::size_t length = 0;
    return (getenv_s(&length, nullptr, 0, "ECHO_SCENE_BUTTON_OWN_SCRIPT_ONLY") == 0 && length != 0) || perf::mutant("button_ancestor_ignored");
}

}  // namespace

std::optional<ScriptModelReach> script_model_reach(u64 script_asset) noexcept {
    const auto row = std::lower_bound(std::begin(kModelShowRows), std::end(kModelShowRows), script_asset,
                                      [](const ScriptModelShowRow& r, u64 asset) { return r.script < asset; });
    if (row == std::end(kModelShowRows) || row->script != script_asset) return std::nullopt;
    return static_cast<ScriptModelReach>(row->reach);
}

bool show_node_reads_actor_variable(u64 script_asset, u64 variable) noexcept {
    return std::binary_search(std::begin(kShownActorVariables), std::end(kShownActorVariables), ShownActorVariable{script_asset, variable});
}

bool canvas_receiver(const model::Actor& actor) noexcept {
    static const CsNameHash receivers[] = {system_of_type("CTextureOverrideCRWin10"), system_of_type("CSharedCanvasUICRWin10")};
    for (const model::ComponentInstance& c : actor.components)
        for (const CsNameHash receiver : receivers)
            if (static_cast<u64>(receiver) != 0 && c.system == receiver) return true;
    return false;
}

RestModels::RestModels(const model::Document& doc) {
    const CsNameHash model_system = system_of_type("CModelCRWin10");
    if (static_cast<u64>(model_system) != 0)
        if (Result<model::FieldRef> flags = model::FieldAccess::resolve(model_system, "component_flags"); flags.ok()) flags_ = flags.value();

    const CsNameHash                    script_system = system_of_type("CScriptCRWin10");
    const Result<model::FieldRef>       asset = model::FieldAccess::resolve(script_system, "scriptasset");
    const Result<model::NestedFieldRef> id = model::NestedAccess::resolve(script_system, "actordata", "id");
    const Result<model::NestedFieldRef> name = model::NestedAccess::resolve(script_system, "actordata", "name");
    const Result<model::NestedFieldRef> target = model::NestedAccess::resolve(script_system, "actordata", "actor_name");
    const bool actor_rows = id.ok() && name.ok() && target.ok();
    // An actor a show node names is shown on that script's events, not at rest. The must-fail takes it as reached.
    const bool named_reached = perf::mutant("script_reaches_named_actors");
    const bool any_script_shows = perf::mutant("script_shows_any_model");

    std::unordered_set<u64>                      scripted;   // ActorId: runs any script
    std::unordered_set<u64>                      named;      // nodeid
    std::unordered_map<u64, const model::Actor*> by_id;
    by_id.reserve(doc.actors.size());
    for (const model::Actor& actor : doc.actors) {
        by_id.emplace(static_cast<u64>(actor.id), &actor);
        for (const model::ComponentInstance& c : actor.components) {
            if (static_cast<u64>(script_system) == 0 || c.system != script_system) continue;
            scripted.insert(static_cast<u64>(actor.id));
            const u64 script = asset.ok() ? u64_of(model::FieldAccess::read(c, asset.value())) : 0;
            // A script with no lifted graph (a user's, or one the lift missed) may show its own actor's model.
            ScriptModelReach reach = script_model_reach(script).value_or(ScriptModelReach::OwnActor);
            if (any_script_shows && reach == ScriptModelReach::None) reach = ScriptModelReach::OwnActor;
            if (reach == ScriptModelReach::None) continue;
            script_shown_.insert(static_cast<u64>(actor.id));
            if (reach != ScriptModelReach::NamedActors || !actor_rows) continue;
            const auto ids = model::NestedAccess::read(c, id.value());
            const auto names = model::NestedAccess::read(c, name.value());
            const auto targets = model::NestedAccess::read(c, target.value());
            for (std::size_t r = 0; r < targets.size() && r < ids.size() && r < names.size(); ++r)
                if (show_node_reads_actor_variable(script, u64_of(ids[r])) || show_node_reads_actor_variable(script, u64_of(names[r])))
                    named.insert(u64_of(targets[r]));
        }
    }
    for (const model::Actor& actor : doc.actors)
        if (named.contains(static_cast<u64>(actor.nodeid))) (named_reached ? script_shown_ : shown_later_).insert(static_cast<u64>(actor.id));

    const auto below = [&](const model::Actor& actor, const std::unordered_set<u64>& owners) {
        std::size_t hops = 0;
        for (const model::Actor* at = &actor; at->parent && hops < doc.actors.size(); ++hops) {
            const auto parent = by_id.find(static_cast<u64>(*at->parent));
            if (parent == by_id.end()) return false;
            if (owners.contains(parent->first)) return true;
            at = parent->second;
        }
        return false;
    };
    const CsNameHash button_system = system_of_type("CR15ButtonInteractCRWin10");
    if (static_cast<u64>(button_system) == 0) return;
    const bool own_script_only = ancestors_ignored_by_mutant();
    for (const model::Actor& actor : doc.actors) {
        if (!has_system(actor, button_system)) continue;
        const bool owned = !own_script_only && !scripted.contains(static_cast<u64>(actor.id)) && below(actor, scripted);
        (owned ? owned_buttons_ : free_buttons_).insert(static_cast<u64>(actor.id));
    }
}

ModelRest RestModels::at_rest(const model::Actor& actor, const model::ComponentInstance& model_row) const {
    // A registry without the flags field keeps every row drawn rather than guessing.
    const model::FieldValue* value = flags_ ? model::FieldAccess::read(model_row, *flags_) : nullptr;
    const u32*               flags = value != nullptr ? std::get_if<u32>(&value->v) : nullptr;
    if (flags == nullptr || (*flags & kModelStartVisible) != 0) return ModelRest::StartVisible;
    // Ruling #209b: a script on an ancestor owns a button's visibility. Arena's arm-computer matchmaking button
    // has no world spot of its own; its parent's ui_mp_arm_mm_interface script enables and places it when the
    // menu opens.
    if (owned_buttons_.contains(static_cast<u64>(actor.id))) return ModelRest::Hidden;
    if (script_shown_.contains(static_cast<u64>(actor.id))) return ModelRest::ShownByScript;
    if (free_buttons_.contains(static_cast<u64>(actor.id))) return ModelRest::Button;
    return ModelRest::Hidden;
}

}  // namespace echo::codecs

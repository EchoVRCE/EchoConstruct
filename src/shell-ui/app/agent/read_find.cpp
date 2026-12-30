// The `find` and `describe` read kinds: the entity registry as ec_read entries. Main thread, since adapters read the
// controller's document, materials and bake state, except a collision-only find, which the worker answers from the
// listing its prefetch captured.
#include <ui/controller.hpp>

#include "agent/collision_entities.hpp"
#include "agent/entity_registry.hpp"
#include "agent/op_registry.hpp"

namespace echo::agent {
namespace {

using Run = Result<Json> (*)(const EntityScope&, const Json&, std::span<const EntityAdapter* const>);

Result<std::string> run_through_registry(const ReadContext& rc, const Json& args, Run run) {
    if (rc.shell == nullptr || !rc.shell->session().is_open()) {
        return Result<std::string>(std::vector<Diagnostic>{agent_error("E_NO_LEVEL", "No level is open", {})});
    }
    Result<EntityScope> scope = entity_scope(rc.shell, rc.snap, args["where"], rc.live);
    if (!scope.has_value()) return Result<std::string>(std::vector<Diagnostic>(scope.diagnostics().begin(), scope.diagnostics().end()));
    scope.value().collision = rc.collision;
    Result<Json> out = run(scope.value(), args, {});
    if (!out.has_value()) return Result<std::string>(std::vector<Diagnostic>(out.diagnostics().begin(), out.diagnostics().end()));
    return out.value().dump();
}

// collision_only_find's shape, on the worker: no controller, the prefetched listing and bake state only.
Result<std::string> run_collision_find(const ReadContext& rc, const Json& args) {
    if (rc.collision == nullptr || !rc.collision->session_open) {
        return Result<std::string>(std::vector<Diagnostic>{agent_error("E_NO_LEVEL", "No level is open", {})});
    }
    Result<EntityScope> scope = entity_scope(nullptr, rc.snap, Json());
    if (!scope.has_value()) return Result<std::string>(std::vector<Diagnostic>(scope.diagnostics().begin(), scope.diagnostics().end()));
    scope.value().collision  = rc.collision;
    scope.value().bake_stale = rc.collision->bake_stale;
    const EntityAdapter* const collision[] = {find_entity_adapter("collision")};
    Result<Json> out = find_entities(scope.value(), args, collision);
    if (!out.has_value()) return Result<std::string>(std::vector<Diagnostic>(out.diagnostics().begin(), out.diagnostics().end()));
    return out.value().dump();
}

const bool registered = [] {
    ReadKindDef find;
    find.kind      = "find";
    find.signature = R"(find {kinds?:[kind], where?, filters?:[{field, op:eq|ne|lt|gt|between|contains|glob|hue_between|near_colour|sat_gt, value, min_coverage?}], fields?:[label|"*colour*"], max?, pixels?:"budget"|"wait"})";
    find.summary   = "Find anything in the level through one registry of kinds (actor, component cards, light, volumetric, material, texture_slot, screen_element, "
                     "colour_source, sound_zone, vis_zone, collision): filter by any field, a label or a typed wildcard (\"*colour*\" is every colour field, texture "
                     "pixels included). Returns ids the edit ops take, the values asked for, `unreachable` (with reason_code) and bake_stale. Texture pixels decode for 8 s and "
                     "the rest is `undecided`; pixels:\"wait\" decodes up to 25 s for a complete answer.";
    find.examples  = {R"({"k":"find","where":{"box":{"center":[0,0,0],"half":[20,10,20]}},"filters":[{"field":"*colour*","op":"hue_between","value":[190,250]}]})",
                      R"({"k":"find","kinds":["light"],"filters":[{"field":"intensity","op":"gt","value":5}],"fields":["colour","range"]})",
                      R"({"k":"find","kinds":["component"],"filters":[{"field":"card","op":"contains","value":"emitter"}],"fields":["*"],"max":20})"};
    find.main_thread_if = [](const Json& args) { return !collision_only_find(args); };
    find.cost_ms        = 50;
    find.prefetch       = prefetch_collision;
    find.run            = [](const ReadContext& rc, const Json& args) {
        return rc.shell == nullptr ? run_collision_find(rc, args) : run_through_registry(rc, args, find_entities);
    };
    register_read_kind(std::move(find));

    ReadKindDef describe;
    describe.kind        = "describe";
    describe.signature   = R"(describe {} | {kind} | {id, sub?, kind?})";
    describe.summary     = "The registry's field schema: {} lists the kinds and what is not covered yet; {kind} gives its typed field descriptors (label, type, "
                           "units, range, editable, why_readonly); {id, sub?} gives one entity's fields with their values.";
    describe.examples    = {R"({"k":"describe"})", R"({"k":"describe","kind":"light"})", R"({"k":"describe","id":"<handle>","sub":"Point Light"})"};
    describe.main_thread = true;
    describe.prefetch    = prefetch_collision;
    describe.run         = [](const ReadContext& rc, const Json& args) { return run_through_registry(rc, args, describe_entities); };
    register_read_kind(std::move(describe));
    return true;
}();

}  // namespace
}  // namespace echo::agent

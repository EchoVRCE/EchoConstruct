// W3-GOALZONES: agent parity for the Goal card's zone handles. mode.goal_zones lists a goal's eight volumes where they
// score; mode.goal_zone_set moves or resizes one in world space, as a handle drag does (ui/goal_zones.hpp), one undo entry.
// trigger.action is the trigger zone card's "What happens" (ui/zone_actions.hpp).
#include <array>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>
#include <echo/document-model/document.hpp>
#include <ui/audio_parts.hpp>
#include <ui/controller.hpp>
#include <ui/gamemode_screen.hpp>
#include <ui/goal_zones.hpp>
#include <ui/inspect.hpp>
#include <ui/inspect_setup.hpp>
#include <ui/zone_actions.hpp>
#include "op_registry.hpp"

namespace echo::agent {
namespace {

constexpr const char* kZoneNames = "respawn_box, goal_box, respawn_sphere, goal_sphere, shot_on_goal_sphere, score_zone_0, score_zone_1, score_zone_2";

std::optional<Vec3> vec3_of(const Json& j) {
    if (!j.is_array() || j.size() != 3) return std::nullopt;
    for (std::size_t i = 0; i < 3; ++i) {
        if (!j[i].is_number()) return std::nullopt;
    }
    return Vec3{static_cast<f32>(j[std::size_t{0}].as_number()), static_cast<f32>(j[1].as_number()), static_cast<f32>(j[2].as_number())};
}

Json numbers(std::initializer_list<f32> values) {
    Json a = Json::array();
    for (const f32 v : values) a.push(Json(static_cast<double>(v)));
    return a;
}

Json zone_json(const ui::GoalZoneSpec& spec, const ui::GoalZone& world) {
    Json row = Json::object();
    row.set("zone", std::string(spec.name));
    row.set("label", std::string(spec.label));
    row.set("used", world.used);
    if (!world.used) return row;
    row.set("center", numbers({world.centre.x, world.centre.y, world.centre.z}));
    if (spec.shape == ui::GoalZoneShape::Box) {
        row.set("half", numbers({world.half.x, world.half.y, world.half.z}));
        row.set("rotation", numbers({world.rotation.x, world.rotation.y, world.rotation.z, world.rotation.w}));
    } else {
        row.set("radius", static_cast<double>(world.half.x));
    }
    return row;
}

struct GoalTarget {
    std::string         handle;
    const model::Actor* actor{};
    int                 component{-1};
};

Result<GoalTarget> goal_target(OpContext& ctx, const Json& args, std::string_view op) {
    const auto refused = [](std::string code, std::string message) {
        return Result<GoalTarget>(std::vector<Diagnostic>{agent_error(std::move(code), std::move(message))});
    };
    Result<std::vector<std::string>> targets = resolve_targets(ctx, targets_of(args), 1);
    if (!targets.ok()) return Result<GoalTarget>(std::vector<Diagnostic>(targets.diagnostics().begin(), targets.diagnostics().end()));
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return Result<GoalTarget>(std::vector<Diagnostic>(live.diagnostics().begin(), live.diagnostics().end()));
    if (live.value().size() != 1) return refused("E_ARGS", std::string(op) + ": `id` names one goal");
    GoalTarget target{.handle = targets.value().front()};
    target.actor = model::find_actor(ctx.shell.document(), live.value().front());
    if (target.actor == nullptr) return refused("E_TARGET_GONE", std::string(op) + ": the goal was deleted earlier in this batch");
    const CsNameHash system = ui::goal_zone_system();
    for (std::size_t i = 0; i < target.actor->components.size(); ++i) {
        if (target.actor->components[i].system == system) target.component = static_cast<int>(i);
    }
    if (target.component < 0) return refused("E_COMPONENT_UNKNOWN", std::string(op) + ": " + target.handle + " is not a goal (it carries no CR15FlagBaseCR)");
    return target;
}

Result<OpResult> run_zones(OpContext& ctx, const Json& args) {
    Result<GoalTarget> target = goal_target(ctx, args, "mode.goal_zones");
    if (!target.ok()) return failed_from(target);
    const model::Actor&             actor = *target.value().actor;
    const model::ComponentInstance& comp = actor.components[static_cast<std::size_t>(target.value().component)];
    const PlacementPoses&           poses = ui::goal_zone_poses(ctx.shell);
    Json                            zones = Json::array();
    for (const ui::GoalZoneSpec& spec : ui::kGoalZones) {
        if (const std::optional<ui::GoalZone> stored = ui::read_goal_zone(comp, spec)) {
            zones.push(zone_json(spec, ui::goal_zone_world(poses, actor, spec, *stored)));
        }
    }
    Json out = Json::object();
    out.set("id", target.value().handle);
    out.set("zones", std::move(zones));
    OpResult result;
    result.resolved = 1;
    result.value_json = out.dump();
    return result;
}

Result<OpResult> run_zone_set(OpContext& ctx, const Json& args) {
    Result<GoalTarget> target = goal_target(ctx, args, "mode.goal_zone_set");
    if (!target.ok()) return failed_from(target);
    const ui::GoalZoneSpec* spec = args["zone"].is_string() ? ui::find_goal_zone(args["zone"].as_string()) : nullptr;
    if (spec == nullptr) return failed("E_ARGS", std::string("mode.goal_zone_set: `zone` is one of ") + kZoneNames);
    const bool box = spec->shape == ui::GoalZoneShape::Box;
    const bool has_center = args.find("center") != nullptr, has_half = args.find("half") != nullptr, has_radius = args.find("radius") != nullptr;
    if (box ? has_radius : has_half) {
        return failed("E_ARGS", "mode.goal_zone_set: " + std::string(spec->name) + " is a " + (box ? "box: give `half`" : "sphere: give `radius`"));
    }
    if (!has_center && !has_half && !has_radius) return failed("E_ARGS", "mode.goal_zone_set: give `center`, and `half` (box) or `radius` (sphere)");

    const model::Actor&             actor = *target.value().actor;
    const int                       index = target.value().component;
    const model::ComponentInstance& comp = actor.components[static_cast<std::size_t>(index)];
    const std::optional<ui::GoalZone> stored = ui::read_goal_zone(comp, *spec);
    if (!stored) return failed("E_UNAVAILABLE", "mode.goal_zone_set: " + target.value().handle + "'s record holds no " + std::string(spec->label));
    const PlacementPoses& poses = ui::goal_zone_poses(ctx.shell);
    ui::GoalZone          world = ui::goal_zone_world(poses, actor, *spec, *stored);
    if (!stored->used) {
        world.centre = actor.transform.pos;
        world.half = {};
    }
    if (has_center) {
        const std::optional<Vec3> centre = vec3_of(args["center"]);
        if (!centre) return failed("E_ARGS", "mode.goal_zone_set: `center` is [x, y, z] in metres, world space");
        world.centre = *centre;
    }
    if (has_half) {
        const std::optional<Vec3> half = args["half"].is_number() ? std::optional(Vec3{static_cast<f32>(args["half"].as_number()),
                                                                                         static_cast<f32>(args["half"].as_number()),
                                                                                         static_cast<f32>(args["half"].as_number())})
                                                                  : vec3_of(args["half"]);
        if (!half || half->x < 0.f || half->y < 0.f || half->z < 0.f) {
            return failed("E_ARGS", "mode.goal_zone_set: `half` is [x, y, z] half sizes in metres (or one number), 0 or more");
        }
        world.half = *half;
    }
    if (has_radius) {
        if (!args["radius"].is_number() || args["radius"].as_number() < 0.0) return failed("E_ARGS", "mode.goal_zone_set: `radius` is metres, 0 or more");
        const f32 r = static_cast<f32>(args["radius"].as_number());
        world.half = {r, r, r};
    }

    const ui::GoalZone next = ui::goal_zone_stored(poses, actor, *spec, world);
    OpResult           result;
    result.changed = {target.value().handle};
    result.resolved = 1;
    result.value_json = zone_json(*spec, ui::goal_zone_world(poses, actor, *spec, next)).dump();
    if (!next.used) result.warnings.push_back(std::string(spec->label) + " has size 0: the game does not use it until it has a size");
    std::vector<ui::FieldWrite> writes;
    for (auto& [field, value] : ui::goal_zone_writes(comp, *spec, next)) writes.push_back({actor.id, index, field, std::move(value)});
    if (writes.empty()) return result;
    return settle(ctx.shell.commit_component_fields(writes, "Resize " + std::string(spec->label)), std::move(result));
}

// ---- trigger.action

namespace zones = ui::zones;

struct ActionName {
    std::string_view name;
    zones::Does      does;
};
constexpr std::array<ActionName, 8> kActionNames{{{"show", zones::Does::Show},
                                                  {"hide", zones::Does::Hide},
                                                  {"open_door", zones::Does::OpenDoor},
                                                  {"play_sound", zones::Does::PlaySound},
                                                  {"message", zones::Does::Message},
                                                  {"point", zones::Does::Point},
                                                  {"teleport", zones::Does::Teleport},
                                                  {"own_script", zones::Does::OwnScript}}};

Json action_json(const ui::EditorController& c, const zones::Wired& wired) {
    const zones::Action& a = wired.action;
    Json                 row = Json::object();
    row.set("does", std::string(std::ranges::find(kActionNames, a.does, &ActionName::does)->name));
    row.set("graph", wired.graph);
    if (a.object) {
        const model::Actor* object = model::find_actor(c.document(), *a.object);
        row.set("object", object != nullptr ? Json(handle_of(*object)) : Json());
    }
    if (a.does == zones::Does::PlaySound) {
        char id[11];
        std::snprintf(id, sizeof id, "0x%08x", a.sound);
        row.set("sound", std::string(id));
    }
    if (a.does == zones::Does::Message) row.set("text", a.text);
    if (a.does == zones::Does::Point) row.set("team", std::string(a.orange ? "orange" : "blue"));
    if (a.does == zones::Does::Teleport) row.set("to", numbers({a.to.x, a.to.y, a.to.z}));
    return row;
}

std::string actions_json(const ui::EditorController& c, ActorId zone) {
    Json out = Json::object();
    for (const zones::When when : {zones::When::Enter, zones::When::Leave}) {
        Json rows = Json::array();
        for (const zones::Wired& wired : zones::wired_actions(c, zone, when)) rows.push(action_json(c, wired));
        out.set(when == zones::When::Enter ? "enter" : "leave", std::move(rows));
    }
    return out.dump();
}

// A sound event by its id ("0x0da43843") or its exact name.
std::optional<u32> sound_named(const std::string& text) {
    std::vector<const ui::SoundEvent*> found;
    const auto                         catalog = ui::sound_events();
    const bool                         is_id = text.starts_with("0x");
    catalog->search(is_id ? std::string() : text, found);
    for (const ui::SoundEvent* e : found) {
        char id[11];
        std::snprintf(id, sizeof id, "0x%08x", static_cast<unsigned>(e->id));
        if (is_id ? text == id : e->name == text) return static_cast<u32>(e->id);
    }
    return std::nullopt;
}

Result<ActorId> one_actor(OpContext& ctx, const Json& target, const std::string& what) {
    const auto refused = [](const auto& r) { return Result<ActorId>(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end())); };
    const Result<std::vector<std::string>> named = resolve_targets(ctx, target, 1);
    if (!named.ok()) return refused(named);
    const Result<std::vector<ActorId>> live = live_actors(ctx, named.value());
    if (!live.ok()) return refused(live);
    if (live.value().size() != 1) return Result<ActorId>(std::vector<Diagnostic>{agent_error("E_ARGS", "trigger.action: " + what + " names one object")});
    return live.value().front();
}

Result<zones::Action> action_from(OpContext& ctx, const Json& args) {
    const auto refused = [](std::string code, std::string why) {
        return Result<zones::Action>(std::vector<Diagnostic>{agent_error(std::move(code), "trigger.action: " + std::move(why))});
    };
    const auto name = std::ranges::find(kActionNames, args["does"].as_string(), &ActionName::name);
    if (name == kActionNames.end()) return refused("E_ARGS", "`does` is show, hide, open_door, play_sound, message, point, teleport or own_script");
    zones::Action action{.does = name->does};
    switch (action.does) {
    case zones::Does::Show:
    case zones::Does::Hide:
    case zones::Does::OpenDoor:
    case zones::Does::Message: {
        const Result<ActorId> object = one_actor(ctx, args["object"], "`object`");
        if (!object.ok()) return Result<zones::Action>(std::vector<Diagnostic>(object.diagnostics().begin(), object.diagnostics().end()));
        action.object = object.value();
        break;
    }
    case zones::Does::PlaySound: {
        const std::optional<u32> sound = sound_named(args["sound"].as_string());
        if (!sound) return refused("E_NOT_FOUND", "`sound` is an event id or name; ec_read {\"k\":\"catalog\",\"domain\":\"sounds\"} lists them");
        action.sound = *sound;
        break;
    }
    case zones::Does::Point:
        if (args["team"].as_string() != "blue" && args["team"].as_string() != "orange") return refused("E_ARGS", "`team` is blue or orange");
        action.orange = args["team"].as_string() == "orange";
        break;
    case zones::Does::Teleport: {
        const std::optional<Vec3> to = vec3_of(args["to"]);
        if (!to) return refused("E_ARGS", "`to` is [x, y, z] in metres, where the player comes out");
        action.to = *to;
        break;
    }
    case zones::Does::OwnScript: break;
    }
    if (action.does == zones::Does::Message) {
        action.text = args["text"].as_string();
        if (action.text.empty()) return refused("E_ARGS", "`text` is what the screen shows");
        const auto texts = ui::gamemode::screen_text_elements(ctx.shell.document(), *model::find_actor(ctx.shell.document(), *action.object));
        const auto element = args["element"].is_string() ? std::ranges::find_if(texts, [&](const auto& e) { return e.element.name == args["element"].as_string(); })
                                                         : texts.begin();
        if (element == texts.end()) return refused("E_NOT_FOUND", "that screen has no such text; screen_elements lists its texts, screen.add makes one");
        action.component = element->component;
        action.element = element->element;
    }
    return action;
}

Result<OpResult> run_trigger_action(OpContext& ctx, const Json& args) {
    const Result<ActorId> target = one_actor(ctx, targets_of(args), "`id`");
    if (!target.ok()) return failed_from(target);
    const ActorId id = target.value();
    const model::Actor* zone = model::find_actor(ctx.shell.document(), id);
    if (zone == nullptr || !zones::is_trigger_zone(*zone)) return failed("E_ARGS", "trigger.action: `id` is a trigger zone (create {\"from\":{\"trigger\":{}}} makes one)");
    const std::string& at = args["when"].as_string();
    if (!args["when"].is_null() && at != "enter" && at != "leave") return failed("E_ARGS", "trigger.action: `when` is enter or leave");
    const zones::When when = at == "leave" ? zones::When::Leave : zones::When::Enter;
    if (!args["remove"].is_null() && (!args["does"].is_null() || !args["replace"].is_null())) return failed("E_ARGS", "trigger.action: `remove` stands alone");

    OpResult result;
    result.resolved = 1;
    if (args["does"].is_null() && args["remove"].is_null()) {
        result.value_json = actions_json(ctx.shell, id);
        return result;
    }
    result.changed = {handle_of(*zone)};
    std::optional<zones::Wired> old;
    if (const Json& row = args["remove"].is_null() ? args["replace"] : args["remove"]; !row.is_null()) {
        std::vector<zones::Wired> wired = zones::wired_actions(ctx.shell, id, when);
        if (!row.is_number() || row.as_number() < 0 || row.as_number() >= static_cast<double>(wired.size()))
            return failed("E_ARGS", "trigger.action: that is no row of the zone's list; call it with only `id` to read the list, rows count from 0");
        old = std::move(wired[static_cast<std::size_t>(row.as_number())]);
    }
    Status done;
    if (args["does"].is_null()) {
        done = zones::remove_action(ctx.shell, id, when, *old);
    } else {
        const Result<zones::Action> action = action_from(ctx, args);
        if (!action.ok()) return failed_from(action);
        const f32 lift = args["lift"].is_number() ? static_cast<f32>(args["lift"].as_number()) : 3.f;
        const Result<std::string> made = old ? zones::change_action(ctx.shell, id, when, *old, action.value(), lift)
                                             : zones::add_action(ctx.shell, id, when, action.value(), lift);
        if (!made.has_value()) return failed_from(made);
    }
    if (done.ok()) result.value_json = actions_json(ctx.shell, id);
    return settle(done, std::move(result));
}

// The Notices row of the trigger zone's card (box_volume_editor.cpp): two bits of its component flags.
Result<OpResult> run_trigger_notices(OpContext& ctx, const Json& args) {
    constexpr u32 kPlayers = 0x10, kAll = 0x40;
    const Result<ActorId> target = one_actor(ctx, targets_of(args), "`id`");
    if (!target.ok()) return failed_from(target);
    const model::Actor* zone = model::find_actor(ctx.shell.document(), target.value());
    if (zone == nullptr || !zones::is_trigger_zone(*zone)) return failed("E_ARGS", "trigger.notices: `id` is a trigger zone");
    const std::string& who = args["who"].as_string();
    if (!args["who"].is_null() && who != "players" && who != "players_and_discs") return failed("E_ARGS", "trigger.notices: `who` is players or players_and_discs");

    for (std::size_t i = 0; i < zone->components.size(); ++i) {
        const model::ComponentInstance&     row = zone->components[i];
        const ui::inspect::ComponentEditor* card = ui::inspect::editor_for(row.system);
        if (card == nullptr || std::string_view(card->type_name) != "CEventCR") continue;
        const std::optional<FieldId> field = ui::inspect::field_id(row.system, "component_flags");
        for (const auto& [id, value] : row.fields) {
            const u32* flags = std::get_if<u32>(&value.v);
            if (!field || id != *field || flags == nullptr) continue;
            const u32 next = who.empty() ? *flags : who == "players" ? (*flags | kPlayers) & ~kAll : *flags | kPlayers | kAll;
            Json      now = Json::object();
            now.set("who", (next & kAll) != 0 ? Json("players_and_discs") : (next & kPlayers) != 0 ? Json("players") : Json());
            OpResult result;
            result.resolved = 1;
            result.value_json = now.dump();
            if (next == *flags) return result;
            result.changed = {handle_of(*zone)};
            model::FieldValue written = value;
            written.v = next;
            const std::vector<ui::FieldWrite> writes{{target.value(), static_cast<int>(i), *field, written}};
            return settle(ctx.shell.commit_component_fields(writes, "Set whom the zone notices"), std::move(result));
        }
    }
    return failed("E_TARGET", "trigger.notices: this zone keeps no flags to set");
}

const bool registered = [] {
    OpDef notices;
    notices.name = "trigger.notices";
    notices.signature = "trigger.notices {id, who?:players|players_and_discs}";
    notices.summary = "Whom a trigger zone notices (its card's Notices). With only `id` it changes nothing. Returns {who}. One undo step.";
    notices.examples = {R"({"op":"trigger.notices","id":"$zone","who":"players_and_discs"})"};
    notices.run = run_trigger_notices;
    register_op(std::move(notices));

    OpDef action;
    action.name = "trigger.action";
    action.signature = "trigger.action {id, when?:enter|leave, does?, object?, sound?, text?, element?, team?, to?, lift?, replace?:row, remove?:row}";
    action.summary = "What happens when a player enters or leaves a trigger zone, as its card in Details sets it. does: show, hide or open_door {object, lift? in "
                     "metres}, play_sound {sound}, message {object: a screen, text, element?}, point {team} (counts in the Zone points mode), teleport {to}, "
                     "own_script (makes a script that starts with the zone). replace or remove names a row of that list. With only `id` it changes nothing. "
                     "Returns the zone's list as {enter, leave}. One undo step.";
    action.examples = {R"({"op":"trigger.action","id":"$zone","does":"teleport","to":[0,1,20]})", R"({"op":"trigger.action","id":"$zone","when":"enter","remove":0})"};
    action.run = run_trigger_action;
    register_op(std::move(action));

    OpDef zones;
    zones.name = "mode.goal_zones";
    zones.signature = "mode.goal_zones {id}";
    zones.summary = "Lists a goal's (CR15FlagBaseCR) eight volumes where they score now, in world space: respawn box, goal box, respawn "
                    "sphere, goal sphere, shot-on-goal sphere and score zones 0-2, each with `used` (size not 0), `center`, and `half` and "
                    "`rotation` (boxes) or `radius` (spheres). They follow the goal when it moves.";
    zones.schema_json = R"({"type":"object","properties":{"id":{"type":"string"}},"required":["id"]})";
    zones.examples = {R"({"op":"mode.goal_zones","id":"$sel"})"};
    zones.undoable = false;
    zones.run = run_zones;
    register_op(std::move(zones));

    OpDef set;
    set.name = "mode.goal_zone_set";
    set.signature = "mode.goal_zone_set {id, zone, center?, half?|radius?}";
    set.summary = "Moves or resizes one of a goal's volumes as the Goal card's viewport handles do: `center` in world space, `half` (box, "
                  "[x, y, z] or one number) or `radius` (sphere) in metres. The editor stores it relative to the goal, so it keeps "
                  "following the goal; size 0 makes the volume unused. One undo entry. Returns the volume as mode.goal_zones lists it.";
    set.schema_json = R"({"type":"object","properties":{"id":{"type":"string"},"zone":{"type":"string","enum":["respawn_box","goal_box",)"
                      R"("respawn_sphere","goal_sphere","shot_on_goal_sphere","score_zone_0","score_zone_1","score_zone_2"]},)"
                      R"("center":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3},)"
                      R"("half":{"oneOf":[{"type":"number"},{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3}]},)"
                      R"("radius":{"type":"number","minimum":0}},"required":["id","zone"]})";
    set.examples = {R"({"op":"mode.goal_zone_set","id":"$sel","zone":"score_zone_0","radius":6})",
                    R"({"op":"mode.goal_zone_set","id":"$sel","zone":"goal_box","half":[1.5,1.2,0.04]})"};
    set.run = run_zone_set;
    register_op(std::move(set));
    return true;
}();

}  // namespace
}  // namespace echo::agent

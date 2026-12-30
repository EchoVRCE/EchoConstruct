// PREFABS (PREFABS_DESIGN_v2 §5.5): prefab.apply, the one op for every prefab of data/templates/prefabs/prefabs.tsv.
#include <echo/foundation/primitives.hpp>
#include <ui/controller.hpp>
#include <ui/door_opening.hpp>
#include <ui/prefabs.hpp>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <string>
#include <vector>

#include "json_util.hpp"
#include "op_registry.hpp"
#include "script_graphs.hpp"
#include "texture_files.hpp"

namespace echo::agent {
namespace {


std::string number_text(double v) {
    char text[32];
    const auto [end, ec] = std::to_chars(text, text + sizeof text, v);
    return ec == std::errc{} ? std::string(text, end) : std::string("nan");
}

// The handle every op takes (row_source.hpp's table), so a handle passed back edits the same object (FWR-96).
std::optional<std::string> object_handle(const OpContext& ctx, ActorId id) {
    return handle_of_id(ctx.shell.document(), id);
}

// A prefab or builder refusal as the op's error: UI.PREFAB.ARGS and EVENT_UNKNOWN keep their own agent codes, every
// other refusal (UI.PREFAB.*, UI.MOVER.*, UI.MOVABLE.*) is E_TARGET carrying its code and text.
Result<OpResult> refused(std::span<const Diagnostic> diags, const std::string& op = "prefab.apply") {
    const Diagnostic& d = diags.front();
    if (d.code == "UI.PREFAB.ARGS" || d.code == "UI.PREFAB.NO_TARGETS") return failed("E_ARGS", op + ": " + d.message);
    if (d.code == "UI.PREFAB.EVENT_UNKNOWN") return failed("E_EVENT_UNKNOWN", op + ": " + d.message);
    if (d.code.starts_with("E_")) return failed(d.code, d.message.starts_with(op) ? d.message : op + ": " + d.message);
    return failed("E_TARGET", op + ": " + d.code + ": " + d.message);
}

std::string arg_names(const ui::Prefab& prefab) {
    std::string names;
    for (const ui::PrefabArg& a : prefab.args) names += (names.empty() ? "" : ", ") + a.name;
    return names.empty() ? std::string("none") : names;
}

// The JSON an agent gives as the text parse_prefab_value reads: [x,y,z], a number, true/false or an event string.
std::optional<std::string> value_text(const ui::PrefabArg& arg, const Json& v) {
    switch (arg.type) {
    case ui::PrefabArgType::Real: return v.is_number() ? std::optional(number_text(v.as_number())) : std::nullopt;
    case ui::PrefabArgType::Vec3: {
        if (!v.is_array() || v.size() != 3) return std::nullopt;
        std::string text;
        for (const Json& n : v.items()) {
            if (!n.is_number()) return std::nullopt;
            text += (text.empty() ? "" : " ") + number_text(n.as_number());
        }
        return text;
    }
    case ui::PrefabArgType::Event: return v.is_string() ? std::optional(v.as_string()) : std::nullopt;
    case ui::PrefabArgType::Bool: return v.is_bool() ? std::optional<std::string>(v.as_bool() ? "on" : "off") : std::nullopt;
    }
    return std::nullopt;
}

const char* type_words(ui::PrefabArgType t) {
    switch (t) {
    case ui::PrefabArgType::Real: return "a number";
    case ui::PrefabArgType::Vec3: return "[x,y,z]";
    case ui::PrefabArgType::Event: return "an event name or \"0x<hash>\"";
    case ui::PrefabArgType::Bool: return "true or false";
    }
    return "?";
}

Json value_json(const ui::PrefabValue& value) {
    if (const double* d = std::get_if<double>(&value.v)) return Json(*d);
    if (const Vec3* p = std::get_if<Vec3>(&value.v)) {
        Json xyz = Json::array();
        xyz.push(Json(static_cast<double>(p->x)));
        xyz.push(Json(static_cast<double>(p->y)));
        xyz.push(Json(static_cast<double>(p->z)));
        return xyz;
    }
    if (const u64* e = std::get_if<u64>(&value.v)) return id_json(HexKey(*e, foundation::k0xHex16));
    return Json(std::get<bool>(value.v));
}

Result<OpResult> run_prefab_apply(OpContext& ctx, const Json& args) {
    std::string why;
    const ui::PrefabLibrary* library = ui::prefabs_for(ctx.shell, &why);
    if (library == nullptr) return failed("E_UNAVAILABLE", "prefab.apply: the prefabs are not loaded: " + why);
    if (!args["prefab"].is_string()) return failed("E_ARGS", "prefab.apply: `prefab` names a prefab; ec_read {\"k\":\"catalog\",\"domain\":\"prefabs\"} lists them");
    const ui::Prefab* prefab = library->find(args["prefab"].as_string());
    if (prefab == nullptr) {
        return failed("E_NOT_FOUND", "prefab.apply: no prefab is named \"" + args["prefab"].as_string() + "\"; ec_read {\"k\":\"catalog\",\"domain\":\"prefabs\"} lists them");
    }
    Result<std::vector<std::string>> targets = resolve_targets(ctx, targets_of(args));
    if (!targets.ok()) return failed_from(targets);
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);

    const Json& given_json = args["args"];
    if (!given_json.is_null() && !given_json.is_object()) return failed("E_ARGS", "prefab.apply: `args` is an object of arg name to value");
    script::EventRegistry& events = level_events(ctx.shell);
    std::vector<ui::PrefabValue> given;
    for (std::size_t i = 0; i < given_json.keys().size(); ++i) {
        const std::string& name  = given_json.keys()[i];
        const auto         found = std::ranges::find(prefab->args, name, &ui::PrefabArg::name);
        if (found == prefab->args.end()) return failed("E_ARGS", "prefab.apply: " + prefab->key + " has no arg " + name + " (its args: " + arg_names(*prefab) + ")");
        const std::optional<std::string> text = value_text(*found, given_json.items()[i]);
        if (!text) return failed("E_ARGS", "prefab.apply: " + name + " is " + type_words(found->type) + ", not " + given_json.items()[i].dump());
        Result<ui::PrefabValue> value = ui::parse_prefab_value(*found, *text, events);
        if (!value.has_value()) return refused(value.diagnostics());
        given.push_back(std::move(value.value()));
    }

    Result<ui::PrefabApplied> applied = ui::apply_prefab(ctx.shell, events, *prefab, live.value(), given, ctx.dry_run, "Make into " + prefab->title);
    if (!applied.has_value()) return refused(applied.diagnostics());

    OpResult result;
    Json     objects = Json::array();
    for (const ActorId id : applied.value().objects) {
        std::optional<std::string> handle = object_handle(ctx, id);
        if (!handle) return failed("E_INTERNAL", "prefab.apply: an object it changed is not in the open level");
        objects.push(Json(*handle));
        result.changed.push_back(std::move(*handle));
    }
    Json graphs = Json::array();
    for (const std::string& g : applied.value().graphs) graphs.push(Json(g));
    Json out = Json::object();
    out.set("prefab", prefab->key);
    out.set("objects", std::move(objects));
    out.set("graphs", std::move(graphs));
    if (ctx.dry_run) {
        Json plan = Json::array();
        for (const ui::PrefabPlanRow& row : applied.value().plan) {
            Json one = Json::object();
            const std::optional<std::string> handle = object_handle(ctx, row.object);
            if (!handle) return failed("E_INTERNAL", "prefab.apply: an object it would change is not in the open level");
            one.set("object", *handle);
            const bool rows = std::ranges::find(prefab->steps, ui::PrefabStepKind::MoverRows) != prefab->steps.end();
            if (rows) {
                one.set("offset", value_json(ui::PrefabValue{"offset", row.offset}));
                one.set("duration", Json(static_cast<double>(row.duration)));
                if (row.turn.x != 0.0f || row.turn.y != 0.0f || row.turn.z != 0.0f) one.set("turn", value_json(ui::PrefabValue{"turn", row.turn}));
            }
            if (!row.graph.empty()) one.set("graph", row.graph);
            Json graph_args = Json::object();
            for (const ui::PrefabValue& v : row.graph_args) graph_args.set(v.name, value_json(v));
            if (!row.graph_args.empty()) one.set("args", std::move(graph_args));
            plan.push(std::move(one));
        }
        out.set("plan", std::move(plan));
    }
    result.resolved   = static_cast<u32>(applied.value().objects.size());
    result.value_json = out.dump();
    return result;
}

// Saving writes a file, not the document: a dry run checks the object and the name and writes nothing.
Result<OpResult> run_prefab_save(OpContext& ctx, const Json& args) {
    std::string why;
    const ui::PrefabLibrary* library = ui::prefabs_for(ctx.shell, &why);
    if (library == nullptr) return failed("E_UNAVAILABLE", "prefab.save: the prefabs are not loaded: " + why);
    if (!args["name"].is_string()) return failed("E_ARGS", "prefab.save: `name` is the saved prefab's title");
    const std::string scope_text = args["scope"].is_string() ? args["scope"].as_string() : std::string("project");
    if (scope_text != "project" && scope_text != "user") return failed("E_ARGS", "prefab.save: `scope` is project or user");
    Result<std::vector<std::string>> targets = resolve_targets(ctx, targets_of(args));
    if (!targets.ok()) return failed_from(targets);
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);
    if (live.value().size() != 1) return failed("E_ARGS", "prefab.save: give one object (`id`), the one Make into made");

    Result<ui::Prefab> prefab = ui::prefab_from_object(ctx.shell, *library, live.value().front(), args["name"].as_string());
    if (!prefab.has_value()) return failed("E_TARGET", "prefab.save: " + prefab.diagnostics().front().code + ": " + prefab.diagnostics().front().message);
    Json out = Json::object();
    out.set("prefab", prefab.value().key);
    out.set("title", prefab.value().title);
    Json defaults = Json::object();
    for (const ui::PrefabArg& a : prefab.value().args) {
        if (a.fallback_event) set_id(defaults, a.name, HexKey(*a.fallback_event, foundation::k0xHex16), IdKind::Event);
        else defaults.set(a.name, a.fallback);
    }
    out.set("args", std::move(defaults));
    if (!ctx.dry_run) {
        const ui::PrefabScope scope = scope_text == "user" ? ui::PrefabScope::User : ui::PrefabScope::Project;
        Result<std::filesystem::path> saved =
            ui::save_prefab(ctx.shell, prefab.value(), scope, false);
        if (!saved.has_value() && args["replace"].as_bool(false) && saved.diagnostics().front().code == "UI.PREFAB.EXISTS") {
            const Status may = user_lets_replace(ctx, "prefab.save", ui::prefab_file(ctx.shell, scope),
                                                 "Replace your saved prefab \"" + prefab.value().title + "\"?\nThe saved one is lost.");
            if (!may.ok()) return settle(may, OpResult{});
            saved = ui::save_prefab(ctx.shell, prefab.value(), scope, true);
        }
        if (!saved.has_value()) {
            const Diagnostic& d = saved.diagnostics().front();
            return failed(d.code == "UI.PREFAB.EXISTS" ? "E_EXISTS" : "E_IO", "prefab.save: " + d.message);
        }
        out.set("file", echo::path_utf8(saved.value()));
    }
    OpResult result;
    result.resolved   = 1;
    result.value_json = out.dump();
    return result;
}

// `want` with what `from` names changed; `what` starts each refusal.
Result<ui::DoorOpening> door_opening_from(OpContext& ctx, const Json& from, const std::string& what, ui::DoorOpening want = {}) {
    const auto bad = [&what](const std::string& why) { return Result<ui::DoorOpening>(std::vector{Diagnostic{Severity::Blocking, "E_ARGS", what + " " + why, {}, {}}}); };
    if (from.is_bool() && from.as_bool()) return want;
    if (!from.is_object()) return bad("is true or {opens, ...}");
    struct Choice { std::string_view name; ui::DoorOpens opens; std::vector<std::string_view> options; };
    static const Choice kChoices[] = {{"near", ui::DoorOpens::Near, {"distance", "stays_open"}},
                                      {"round_start", ui::DoorOpens::RoundStart, {"wait"}},
                                      {"event", ui::DoorOpens::ByObject, {"open_on", "close_on", "stays_open"}}};
    const Choice* choice = from["opens"].is_null() ? std::ranges::find(kChoices, want.opens, &Choice::opens)
                                                   : std::ranges::find(kChoices, from["opens"].as_string(), &Choice::name);
    if (choice == std::end(kChoices)) return bad("opens is near, round_start or event");
    want.opens = choice->opens;
    if (want.opens == ui::DoorOpens::ByObject) {
        if (from["open_on"].is_null() && want.open_on == 0) return bad("with opens:event needs open_on, the event that opens it");
        if (!from["close_on"].is_null()) want.stays_open = 0.f;   // it waits for that event, not for a time
    }
    for (std::size_t i = 0; i < from.keys().size(); ++i) {
        const std::string& name = from.keys()[i];
        const Json&        value = from.items()[i];
        if (name == "opens" || value.is_null()) continue;
        if (std::ranges::find(choice->options, name) == choice->options.end()) return bad("with opens:" + std::string(choice->name) + " has no " + name);
        if (name == "open_on" || name == "close_on") {
            if (!value.is_string()) return bad(name + " is an event name or \"0x<hash>\"");
            const Result<ui::PrefabValue> event = ui::parse_prefab_value({.name = name, .type = ui::PrefabArgType::Event}, value.as_string(), level_events(ctx.shell));
            if (!event.has_value()) return Result<ui::DoorOpening>(std::vector<Diagnostic>(event.diagnostics().begin(), event.diagnostics().end()));
            (name == "open_on" ? want.open_on : want.close_on) = std::get<u64>(event.value().v);
            continue;
        }
        if (!value.is_number()) return bad(name + " is a number");
        (name == "distance" ? want.distance : name == "wait" ? want.wait : want.stays_open) = static_cast<f32>(value.as_number());
    }
    return want;
}

Result<OpResult> run_door_source(OpContext& ctx, const Json& from, const Trs& at) {
    const Result<ui::DoorOpening> opening = door_opening_from(ctx, from, "create: from.door");
    if (!opening.has_value()) return refused(opening.diagnostics(), "create");
    const Result<std::vector<ActorId>> made = ui::add_sliding_door(ctx.shell, level_events(ctx.shell), at, opening.value());
    if (!made.ok()) return refused(made.diagnostics(), "create");
    std::vector<ActorId> pieces = made.value();
    if (const std::optional<ActorId> zone = ui::door_zone(ctx.shell, pieces.back())) pieces.push_back(*zone);
    OpResult result;
    for (const ActorId id : pieces) {
        std::optional<std::string> handle = object_handle(ctx, id);
        if (!handle) return failed("E_INTERNAL", "create: a piece of the door is not in the open level");
        result.added.push_back(std::move(*handle));
    }
    return result;
}

Result<OpResult> run_mover_opens(OpContext& ctx, const Json& args) {
    Result<std::vector<std::string>> targets = resolve_targets(ctx, args["id"], 1);
    if (!targets.ok()) return failed_from(targets);
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);
    if (live.value().size() != 1) return failed("E_ARGS", "mover.opens: `id` names one object that moves");
    const ActorId id = live.value().front();

    Json given = Json::object();
    for (std::size_t i = 0; i < args.keys().size(); ++i) {
        const std::string& name = args.keys()[i];
        if (name != "op" && name != "id") given.set(name, args.items()[i]);
    }
    const Result<ui::DoorOpening> want = door_opening_from(ctx, given, "mover.opens:", ui::door_opening(ctx.shell, id).value_or(ui::DoorOpening{}));
    if (!want.has_value()) return refused(want.diagnostics(), "mover.opens");
    const std::optional<ActorId> zone_before = ui::door_zone(ctx.shell, id);
    const Status set = ui::set_door_opening(ctx.shell, level_events(ctx.shell), id, want.value(), "Change what opens the door");
    if (!set.ok()) return refused(set.diagnostics(), "mover.opens");

    OpResult result;
    result.resolved = 1;
    result.changed.assign(targets.value().begin(), targets.value().end());
    if (const std::optional<ActorId> zone = ui::door_zone(ctx.shell, id); zone && zone != zone_before) {
        if (std::optional<std::string> handle = object_handle(ctx, *zone)) result.added.push_back(std::move(*handle));
    }
    return result;
}

const bool registered = [] {
    CreateSource door;
    door.key       = "door";
    door.signature = "create {from:{door:true | {opens?, distance?, stays_open?, wait?, open_on?, close_on?}}, at, yaw?}";
    door.summary   = "Library > Sliding door: a gate and, in it, a door that slides up into it. One undo step; `added` is the gate, the "
                     "door and, for near, its zone. opens near (the default, also for true): when a player comes within distance "
                     "(4 m), shut stays_open (3 s) after the last one left; on a server that doesn't run the map's scripts each "
                     "player sees only his own door open. round_start: wait (10) seconds after it, until the next round. event: "
                     "open_on opens it; close_on, stays_open seconds or the round's restart shuts it.";
    door.examples  = {R"({"op":"create","from":{"door":true},"at":[0,0,8],"as":"$door"})",
                      R"({"op":"create","from":{"door":{"opens":"round_start","wait":20}},"at":[0,0,8]})"};
    door.run       = run_door_source;
    register_create_source(std::move(door));

    OpDef opens;
    opens.name      = "mover.opens";
    opens.signature = "mover.opens {id, opens?:near|round_start|event, distance?, stays_open?, wait?, open_on?, close_on?}";
    opens.summary   = "What opens an object that already slides or turns (Details, Movement, Opens); the options are those of create "
                      "{from:{door}}. What you leave out stays as it is, and with only id a door that opens near gets its deleted zone "
                      "back. It replaces the object's door script in one undo step; `added` is a new zone. An object whose script does "
                      "more than move it is refused: change that script instead.";
    opens.schema_json = R"({"type":"object","properties":{"id":{},"opens":{"type":"string","enum":["near","round_start","event"]},"distance":{"type":"number"},"stays_open":{"type":"number"},"wait":{"type":"number"},"open_on":{"type":"string"},"close_on":{"type":"string"}},"required":["id"]})";
    opens.examples  = {R"({"op":"mover.opens","id":"$door","opens":"near","distance":6})",
                       R"({"op":"mover.opens","id":"$door","opens":"event","open_on":"nevt_round_start","close_on":"nevt_round_restart"})"};
    opens.run       = run_mover_opens;
    register_op(std::move(opens));

    OpDef save;
    save.name      = "prefab.save";
    save.signature = "prefab.save {id, name, scope?, replace?}";
    save.summary   = "Saves an object Make into made (a door, platform or movable object, as the user then set it up) as a prefab "
                     "named `name`: the same steps, every arg's default the object's own value (its open offset and time, its "
                     "graph's events and switches). scope project (the default; beside the project file) or user (every project). "
                     "It is listed by ec_read catalog prefabs and applied with prefab.apply like the built-in ones. An existing "
                     "name is E_EXISTS unless replace is true. Writes a file, not the level: nothing to undo.";
    save.schema_json = R"({"type":"object","properties":{"id":{},"name":{"type":"string"},"scope":{"type":"string","enum":["project","user"]},"replace":{"type":"boolean"}},"required":["id","name"]})";
    save.examples  = {R"({"op":"prefab.save","id":"$door","name":"Hangar door","scope":"user"})"};
    save.run       = run_prefab_save;
    register_op(std::move(save));

    OpDef apply;
    apply.name      = "prefab.apply";
    apply.signature = "prefab.apply {id|ids, prefab, args?}";
    apply.summary   = "Makes placed or imported models a prefab from data/templates/prefabs/prefabs.tsv (slide, rotate, door, platform, movable; "
                      "ec_read catalog prefabs lists each with its args) as ONE undo step on any map. A door or platform gets the "
                      "stock mover rows and, per object, a door_stock graph on the level host that opens on open_on and closes on "
                      "close_on or also_close_on (round start, restart and reset by default); a door's collision is off while it "
                      "is open. Values are per object: a given arg, else the object's own mover rows, else the default. An object "
                      "a graph already drives is refused (E_TARGET naming the graph): change its triggers with the script ops. "
                      "args: events as a name or \"0x<hash>\", offset [x,y,z], numbers, true/false. A dry run returns the plan.";
    apply.schema_json = R"({"type":"object","properties":{"id":{},"ids":{},"prefab":{"type":"string"},"args":{"type":"object"}},"required":["prefab"]})";
    apply.examples  = {R"({"op":"prefab.apply","id":"$door","prefab":"door"})",
                       R"({"op":"prefab.apply","ids":["$lift1","$lift2"],"prefab":"platform","args":{"offset":[0,4,0],"duration":3,"auto_close":5}})",
                       R"({"op":"prefab.apply","id":"$crate","prefab":"movable"})"};
    apply.run       = run_prefab_apply;
    register_op(std::move(apply));
    return true;
}();

}  // namespace
}  // namespace echo::agent

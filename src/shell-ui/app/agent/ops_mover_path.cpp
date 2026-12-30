// W2-PATH: mover.path, the op behind Make it move, Path and the Movement card's path edits, and ec_read mover_path.
#include <ui/controller.hpp>
#include <ui/mover_path.hpp>
#include <ui/session.hpp>

#include <charconv>
#include <cmath>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

#include "json_util.hpp"
#include "row_source.hpp"
#include "op_registry.hpp"
#include "script_graphs.hpp"

namespace echo::agent {
namespace {


const char* loop_name(ui::PathLoop loop) {
    return loop == ui::PathLoop::Once ? "once" : loop == ui::PathLoop::Loop ? "loop" : "back_and_forth";
}

Json xyz(Vec3 v) {
    Json out = Json::array();
    out.push(static_cast<double>(v.x));
    out.push(static_cast<double>(v.y));
    out.push(static_cast<double>(v.z));
    return out;
}

Json plan_json(const ui::PathPlan& plan) {
    Json out = Json::object();
    Json points = Json::array();
    for (const Vec3& p : plan.points) points.push(xyz(p));
    Json seconds = Json::array();
    for (const f32 t : plan.seconds) seconds.push(static_cast<double>(t));
    out.set("points", std::move(points));
    out.set("seconds", std::move(seconds));
    out.set("loop", loop_name(plan.loop));
    if (plan.start_on != 0) set_id(out, "start_on", HexKey(plan.start_on, foundation::k0xHex16), IdKind::Event);
    else out.set("start_on", "round_start");
    return out;
}

Json legs_json(std::span<const ui::PathLeg> legs) {
    Json out = Json::array();
    for (const ui::PathLeg& leg : legs) {
        Json row = Json::object();
        set_id(row, "row", HexKey(static_cast<u64>(leg.name), foundation::k0xHex16), IdKind::Field);
        row.set("begin", xyz(leg.begin));
        row.set("end", xyz(leg.end));
        row.set("seconds", static_cast<double>(leg.seconds));
        out.push(std::move(row));
    }
    return out;
}

// args -> plan. `seconds` is one number (the whole trip at one speed) or one per leg.
Result<OpResult> parse_plan(OpContext& ctx, const Json& args, const model::Actor& actor, ui::PathPlan& plan) {
    const Json& points  = args["points"];
    const Json& seconds = args["seconds"];
    const Json& loop    = args["loop"];
    const Json& start   = args["start_on"];
    const auto usage = [] {
        return failed("E_ARGS", "mover.path: `points` is [[x,y,z],...] in world metres (2 to 16; the first is where the object rests, "
                                "so it defaults to the object's place when you give the rest only with from_here:true), `seconds` one "
                                "number for the whole trip or one per leg, `loop` once|back_and_forth|loop, `start_on` an event as "
                                "\"0x<hash>\" (default round start)");
    };
    if (!points.is_array() || !(seconds.is_number() || seconds.is_array()) || !(loop.is_null() || loop.is_string()) ||
        !(start.is_null() || start.is_string())) {
        return usage();
    }
    if (args["from_here"].as_bool()) plan.points.push_back(actor.transform.pos);
    for (std::size_t i = 0; i < points.size(); ++i) {
        const Json& p = points[i];
        if (!p.is_array() || p.size() != 3 || !p[std::size_t{0}].is_number() || !p[std::size_t{1}].is_number() || !p[std::size_t{2}].is_number()) return usage();
        plan.points.push_back({static_cast<f32>(p[std::size_t{0}].as_number()), static_cast<f32>(p[std::size_t{1}].as_number()),
                               static_cast<f32>(p[std::size_t{2}].as_number())});
    }
    const std::string& mode = loop.as_string();
    if (loop.is_null() || mode == "back_and_forth") plan.loop = ui::PathLoop::BackAndForth;
    else if (mode == "once") plan.loop = ui::PathLoop::Once;
    else if (mode == "loop") plan.loop = ui::PathLoop::Loop;
    else return usage();
    if (seconds.is_number()) {
        // One speed for the whole trip: each leg gets its share of the time by its length.
        plan.seconds.assign(ui::path_leg_count(plan), 1.0f);
        f32              metres = 0.0f;
        std::vector<f32> lengths;
        for (std::size_t i = 0; i < plan.seconds.size(); ++i) {
            const Vec3 a = plan.points[i], b = plan.points[(i + 1) % plan.points.size()];
            const f32  len = std::sqrt((b.x - a.x) * (b.x - a.x) + (b.y - a.y) * (b.y - a.y) + (b.z - a.z) * (b.z - a.z));
            lengths.push_back(len);
            metres += len;
        }
        const f32 total = static_cast<f32>(seconds.as_number());
        for (std::size_t i = 0; i < lengths.size(); ++i) plan.seconds[i] = metres > 0.0f ? total * lengths[i] / metres : total;
    } else {
        for (std::size_t i = 0; i < seconds.size(); ++i) {
            if (!seconds[i].is_number()) return usage();
            plan.seconds.push_back(static_cast<f32>(seconds[i].as_number()));
        }
    }
    if (start.is_string()) {
        const std::string& text = start.as_string();
        const std::optional<u64> event = event_of(ctx.shell, text);
        if (!event || level_events(ctx.shell).find(*event) == nullptr)
            return failed("E_EVENT_UNKNOWN", "mover.path: " + text + " is no event the game or this level knows");
        plan.start_on = *event;
    }
    return OpResult{};
}

// The movable copy of the fixed prop a waiting mover.path moves; main thread.
std::optional<ui::MovableCopy> g_copy;

bool mover_path_ready(const OpContext& ctx, const Json& args) {
    if (ctx.dry_run) return true;
    const Result<std::vector<std::string>> targets = resolve_targets(ctx, targets_of(args));
    if (!targets.ok()) return true;
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok() || live.value().size() != 1) return true;
    const ActorId       id    = live.value().front();
    const model::Actor* actor = model::find_actor(ctx.shell.document(), id);
    if (actor == nullptr || !ui::is_fixed_game_prop(ctx.shell.document(), *actor)) return true;
    if (!g_copy || g_copy->prop() != id || !g_copy->fits(ctx.shell)) g_copy.emplace(ctx.shell, id);
    return g_copy->ready(ctx.shell);
}

Result<OpResult> run_mover_path(OpContext& ctx, const Json& args) {
    Result<std::vector<std::string>> targets = resolve_targets(ctx, targets_of(args));
    if (!targets.ok()) return failed_from(targets);
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);
    if (live.value().size() != 1) return failed("E_ARGS", "mover.path: a path moves one object; give one id");
    const ActorId       id    = live.value().front();
    const model::Actor* actor = model::find_actor(ctx.shell.document(), id);
    if (actor == nullptr) return failed("E_TARGET_GONE", "mover.path: the object is gone");
    ui::PathPlan plan;
    if (Result<OpResult> bad = parse_plan(ctx, args, *actor, plan); !bad.ok()) return bad;
    ui::merge_close_points(plan);
    std::vector<ui::PathLeg> legs;
    if (const Status refused = ui::path_legs(plan, legs); !refused.ok()) {
        const Diagnostic& d = refused.diagnostics().front();
        return failed(d.code == "UI.PATH.ARGS" ? "E_ARGS" : "E_TARGET", "mover.path: " + d.code + ": " + d.message);
    }
    OpResult result;
    result.changed.assign(targets.value().begin(), targets.value().end());
    result.resolved = 1;
    Json value = Json::object();
    value.set("plan", plan_json(plan));
    value.set("rows", legs_json(legs));
    result.value_json = value.dump();
    if (ctx.dry_run) return result;
    ActorId      moved = id;
    const Status made  = ui::make_path_mover(ctx.shell, level_events(ctx.shell), id, std::move(plan), "Mover path", &moved, g_copy ? &*g_copy : nullptr);
    g_copy.reset();
    if (moved != id) {   // a fixed prop's movable copy
        if (const model::Actor* copy = model::find_actor(ctx.shell.document(), moved)) result.changed.assign(1, handle_of(*copy));
    }
    return settle(made, std::move(result));
}

Result<std::string> read_mover_path(const ReadContext& rc, const Json& args) {
    const auto refused = [](std::string code, std::string message) {
        return Result<std::string>(std::vector<Diagnostic>{agent_error(std::move(code), std::move(message))});
    };
    ui::EditorController& c = *rc.shell;
    if (!c.session().is_open()) return refused("E_NO_LEVEL", "No level is open");
    const std::string& handle = args["id"].as_string();
    const model::Actor* actor = nullptr;
    if (handle_kind(handle) == HandleKind::Actor) {
        if (const std::optional<ActorId> id = actor_of_handle(c.document(), handle)) actor = model::find_actor(c.document(), *id);
    } else {
        for (const model::Actor& a : c.document().actors) {
            if (a.name == handle) {
                actor = &a;
                break;
            }
        }
    }
    if (actor == nullptr) return refused("E_TARGET", "mover_path: `id` is an object's handle from find, or its name");
    const std::optional<ui::PathShape> shape = ui::path_shape(c.document(), c.session().graphs().get(), c.session().export_map_name(), *actor);
    Json out = Json::object();
    out.set("path", shape.has_value());
    if (shape) {
        out.set("plan", plan_json(shape->plan));
        out.set("graph", shape->graph);
        Json rows = Json::array();
        for (const Symbol64 row : shape->rows) rows.push(id_json(HexKey(static_cast<u64>(row), foundation::k0xHex16)));
        out.set("rows", std::move(rows));
    }
    return out.dump();
}

const bool registered = [] {
    OpDef path;
    path.name      = "mover.path";
    path.signature = "mover.path {id, points:[[x,y,z],...], from_here?, seconds:number|[per leg], loop?:once|back_and_forth|loop, start_on?}";
    path.summary   = "Makes one object travel through 2 to 16 points (Make it move, Path) as ONE undo step: one stock platform row per "
                     "leg and a driver graph of stock nodes on the level host that runs the legs in turn from start_on (round start by "
                     "default), pausing 0.05 s at each point. points[0] is where it rests (from_here:true puts the object's place "
                     "first); seconds is the whole trip at one speed or one time per leg (Loop adds the leg back to the first point; "
                     "back_and_forth returns on the same times). Calling it again on the object replaces its path, a Slide's rows and "
                     "graph included. Its collision moves with it. A dry run returns the plan and the rows. ec_read mover_path reads one.";
    path.schema_json = R"({"type":"object","properties":{"id":{},"points":{"type":"array"},"from_here":{"type":"boolean"},"seconds":{},"loop":{"type":"string"},"start_on":{"type":"string"}},"required":["id","points","seconds"]})";
    path.examples  = {R"({"op":"mover.path","id":"$lift","from_here":true,"points":[[0,4,0],[6,4,0]],"seconds":[2,3],"loop":"back_and_forth"})",
                      R"({"op":"mover.path","id":"$cart","points":[[0,0,0],[10,0,0],[10,0,10],[0,0,10]],"seconds":16,"loop":"loop"})"};
    path.run       = run_mover_path;
    path.ready     = mover_path_ready;
    register_op(std::move(path));

    ReadKindDef read;
    read.kind        = "mover_path";
    read.signature   = "mover_path {id}";
    read.summary     = "An object's path (mover.path): points, per-leg seconds, loop, start_on, its leg rows and driver graph; path:false when it has none.";
    read.main_thread = true;
    read.run         = read_mover_path;
    register_read_kind(std::move(read));
    return true;
}();

}  // namespace
}  // namespace echo::agent

// The test loop's agent ops: what changed since the last Play (play.changes) and where the next Play starts (play.start).

#include <optional>
#include <string>
#include <utility>

#include <ui/play_job.hpp>

#include "json_util.hpp"
#include "op_registry.hpp"

namespace echo::shell {
namespace {

// The test loop's state lives here, not in play_changes.cpp or play_panel.cpp: echo_agent is linked into test exes
// that do not compile the editor's app sources, and this op reads and sets it.
struct PlayLoopState {
    std::optional<ui::PlayMark> mark;
    u64                         mark_serial{};
    ui::PlayStart               start;   // Play from here; Camera takes the viewport camera at each click
};

PlayLoopState& loop_state() {
    static PlayLoopState state;
    return state;
}

}  // namespace

const ui::PlayMark* last_play_mark() { return loop_state().mark ? &*loop_state().mark : nullptr; }

void record_play_mark(ui::PlayMark mark) {
    loop_state().mark = std::move(mark);
    ++loop_state().mark_serial;
}

u64 play_mark_serial() { return loop_state().mark_serial; }

ui::PlayStart& play_start_choice() { return loop_state().start; }

}  // namespace echo::shell

namespace echo::agent {
namespace {

const char* kind_name(ui::ObjectChangeKind kind) {
    switch (kind) {
        case ui::ObjectChangeKind::Added:   return "added";
        case ui::ObjectChangeKind::Removed: return "removed";
        case ui::ObjectChangeKind::Moved:   return "moved";
        case ui::ObjectChangeKind::Changed: return "changed";
    }
    return "";
}

const char* start_name(ui::PlayStart::Kind kind) {
    switch (kind) {
        case ui::PlayStart::Camera:  return "camera";
        case ui::PlayStart::Spawn:   return "spawn";
        case ui::PlayStart::Default: break;
    }
    return "default";
}

Json strings(const std::vector<std::string>& lines) {
    Json out = Json::array();
    for (const std::string& line : lines) out.push(line);
    return out;
}

Result<OpResult> run_play_changes(OpContext& ctx, const Json&) {
    const ui::PlayChanges changes = ui::play_changes(shell::last_play_mark(), ctx.shell.document(),
                                                     ui::play_inputs(ctx.shell, ui::JobRequest{}), ctx.shell.session().names());
    Json out = Json::object();
    out.set("nothing_to_compare", changes.nothing_to_compare);
    out.set("same", changes.same);
    Json objects = Json::array();
    for (const ui::ObjectChange& change : changes.objects) {
        Json row = Json::object();
        row.set("label", change.label);
        row.set("change", std::string(kind_name(change.kind)));
        if (change.kind != ui::ObjectChangeKind::Removed) row.set("actor", static_cast<double>(static_cast<u32>(change.actor)));
        if (change.goal) row.set("goal", true);
        if (change.spawn) row.set("spawn", true);
        objects.push(std::move(row));
    }
    out.set("objects", std::move(objects));
    out.set("edits", strings(changes.edits));
    out.set("undone", strings(changes.undone));
    out.set("what_to_check", strings(changes.what_to_check));
    OpResult result;
    result.value_json = out.dump();
    return result;
}

Json start_json(const ui::PlayStart& start) {
    Json out = Json::object();
    out.set("from", std::string(start_name(start.kind)));
    if (start.kind == ui::PlayStart::Spawn) out.set("spawn", static_cast<double>(static_cast<u32>(start.spawn)));
    return out;
}

// The same choice as the Play panel's "Start from": Camera takes the viewport camera when Play is pressed.
Result<OpResult> run_play_start(OpContext& ctx, const Json& args) {
    ui::PlayStart next = shell::play_start_choice();
    if (const Json* from = args.find("from")) {
        const std::string name = from->is_string() ? from->as_string() : std::string();
        if (name == "default") next.kind = ui::PlayStart::Default;
        else if (name == "camera") next.kind = ui::PlayStart::Camera;
        else if (name == "spawn") next.kind = ui::PlayStart::Spawn;
        else return failed("E_ARGS", "play.start: from is \"default\", \"camera\" or \"spawn\"");
    }
    if (const Json* spawn = args.find("spawn")) {
        if (!spawn->is_number()) return failed("E_ARGS", "play.start: spawn is the spawn point's actor id (scene.find kind spawn)");
        next.spawn = static_cast<ActorId>(static_cast<u32>(spawn->as_number()));
    }
    OpResult result;
    if (next.kind == ui::PlayStart::Spawn) {
        bool listed = false;
        for (const ui::SpawnChoice& choice : ui::play_start_spawns(ctx.shell.document())) listed = listed || choice.actor == next.spawn;
        if (!listed) return failed("E_ARGS", "play.start: spawn is not a team spawn point of the open level; scene.find lists them");
    }
    if (!ctx.dry_run) shell::play_start_choice() = next;
    result.value_json = start_json(next).dump();
    return result;
}

const bool registered = [] {
    OpDef changes;
    changes.name      = "play.changes";
    changes.signature = "play.changes {}";
    changes.summary   = "What changed since the last Play that reached the game: objects added, removed, moved or changed (by "
                        "their names), the edits done and undone since, and what to check in game. nothing_to_compare before the "
                        "first Play; same when the next Play would start the same map again.";
    changes.examples  = {R"({"op":"play.changes"})"};
    changes.undoable  = false;
    changes.run       = run_play_changes;
    register_op(std::move(changes));

    OpDef start;
    start.name      = "play.start";
    start.signature = "play.start {from?: \"default\"|\"camera\"|\"spawn\", spawn?: actor}";
    start.summary   = "Where the next Play starts the player (the arrow beside Play): the level's spawn points, the viewport camera, or "
                      "one spawn point. Only that Play's copy of the level moves; the project and Export never change. Returns the choice.";
    start.examples  = {R"({"op":"play.start","from":"camera"})", R"({"op":"play.start","from":"spawn","spawn":42})"};
    start.undoable  = false;
    start.run       = run_play_start;
    register_op(std::move(start));
    return true;
}();

}  // namespace
}  // namespace echo::agent

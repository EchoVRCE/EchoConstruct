// W3-HIDE for the assistant: the Scene list's Hide, Isolate, Show all and Lock as ops, and the `view` read. View state
// only, the same calls the GUI makes (ui/view_hide.hpp): an undo step each, nothing in the document or the export.
#include <string>
#include <vector>

#include <ui/controller.hpp>
#include <ui/view_hide.hpp>
#include "json_util.hpp"
#include "op_registry.hpp"
#include "row_source.hpp"

namespace echo::agent {
namespace {

Result<std::vector<ActorId>> targets(OpContext& ctx, const Json& args, const char* op) {
    if (!args.find("ids") && !args.find("id")) return Result<std::vector<ActorId>>(std::vector<Diagnostic>{agent_error("E_ARGS", std::string(op) + ": give `ids`")});
    Result<std::vector<std::string>> handles = resolve_targets(ctx, targets_of(args));
    if (!handles.has_value()) return Result<std::vector<ActorId>>(std::vector<Diagnostic>(handles.diagnostics().begin(), handles.diagnostics().end()));
    return live_actors(ctx, handles.value());
}

std::optional<bool> on_arg(const Json& args) {
    if (args["on"].is_null()) return true;
    if (!args["on"].is_bool()) return std::nullopt;
    return args["on"].as_bool();
}

OpResult counts(const ui::EditorController& c) {
    Json value = Json::object();
    value.set("hidden", Json(static_cast<u64>(ui::hidden_actor_count(c))));
    value.set("locked", Json(static_cast<u64>(ui::locked_actor_count(c))));
    value.set("isolating", ui::isolating(c));
    OpResult result;
    result.value_json = value.dump();
    return result;
}

// view.hide {ids, on?}
Result<OpResult> run_hide(OpContext& ctx, const Json& args) {
    const std::optional<bool> on = on_arg(args);
    if (!on) return failed("E_ARGS", "view.hide: `on` is true or false");
    Result<std::vector<ActorId>> ids = targets(ctx, args, "view.hide");
    if (!ids.has_value()) return Result<OpResult>(std::vector<Diagnostic>(ids.diagnostics().begin(), ids.diagnostics().end()));
    if (!ctx.dry_run) ui::set_actors_hidden(ctx.shell, ids.value(), *on);
    return counts(ctx.shell);
}

// view.lock {ids, on?}
Result<OpResult> run_lock(OpContext& ctx, const Json& args) {
    const std::optional<bool> on = on_arg(args);
    if (!on) return failed("E_ARGS", "view.lock: `on` is true or false");
    Result<std::vector<ActorId>> ids = targets(ctx, args, "view.lock");
    if (!ids.has_value()) return Result<OpResult>(std::vector<Diagnostic>(ids.diagnostics().begin(), ids.diagnostics().end()));
    if (!ctx.dry_run) ui::set_actors_locked(ctx.shell, ids.value(), *on);
    return counts(ctx.shell);
}

// view.isolate {ids} | {} (leaves isolate)
Result<OpResult> run_isolate(OpContext& ctx, const Json& args) {
    if (!args.find("ids") && !args.find("id")) {
        if (!ui::isolating(ctx.shell)) return failed("E_ARGS", "view.isolate: give `ids` to keep in view (no ids leaves isolate)");
        if (!ctx.dry_run) ui::leave_isolate(ctx.shell);
        return counts(ctx.shell);
    }
    Result<std::vector<ActorId>> ids = targets(ctx, args, "view.isolate");
    if (!ids.has_value()) return Result<OpResult>(std::vector<Diagnostic>(ids.diagnostics().begin(), ids.diagnostics().end()));
    if (ids.value().empty()) return failed("E_TARGET_UNKNOWN", "view.isolate: no object matched `ids`");
    if (!ctx.dry_run) ui::isolate_actors(ctx.shell, ids.value());
    return counts(ctx.shell);
}

Result<OpResult> run_show_all(OpContext& ctx, const Json&) {
    if (!ctx.dry_run) ui::show_all_actors(ctx.shell);
    return counts(ctx.shell);
}

Result<std::string> read_view(const ReadContext& rc, const Json&) {
    if (rc.shell == nullptr) return Result<std::string>(std::vector<Diagnostic>{agent_error("E_INTERNAL", "view: read on the main thread only")});
    const ui::EditorController& c = *rc.shell;
    const ui::ActorVisibility&  v = c.visibility();
    Json out = Json::object();
    out.set("hidden", Json(static_cast<u64>(ui::hidden_actor_count(c))));
    out.set("locked", Json(static_cast<u64>(ui::locked_actor_count(c))));
    out.set("isolating", ui::isolating(c));
    Json hidden = Json::array();
    Json locked = Json::array();
    for (const model::Actor& actor : c.document().actors) {
        if (hidden.size() < 100 && v.hidden_tree.contains(static_cast<u32>(actor.id))) hidden.push(Json(handle_of(actor)));
        if (locked.size() < 100 && v.locked.contains(static_cast<u32>(actor.id))) locked.push(Json(handle_of(actor)));
    }
    out.set("hidden_ids", std::move(hidden));
    out.set("locked_ids", std::move(locked));
    return out.dump();
}

void add_op(std::string name, std::string signature, std::string summary, std::string example,
            Result<OpResult> (*run)(OpContext&, const Json&)) {
    OpDef op;
    op.name      = std::move(name);
    op.signature = std::move(signature);
    op.summary   = std::move(summary);
    op.examples  = {std::move(example)};
    op.undoable  = false;
    op.run       = run;
    register_op(std::move(op));
}

const bool registered = [] {
    add_op("view.hide", "view.hide {ids, on?}",
           "Hides objects (and what is under them) in the editor's viewport; on:false shows them again. Editor view only: "
           "the level, the export and every read are unchanged, one undo step, saved with the project. Returns the counts.",
           R"({"op":"view.hide","ids":"$sel"})", run_hide);
    add_op("view.isolate", "view.isolate {ids?}",
           "Hides everything but `ids` and what is under them; with no ids, leaves isolate and brings back exactly what was "
           "hidden before. Editor view only.",
           R"({"op":"view.isolate","ids":["<handle>"]})", run_isolate);
    add_op("view.show_all", "view.show_all {}", "Shows every hidden object and leaves isolate; locks stay. Editor view only.",
           R"({"op":"view.show_all"})", run_show_all);
    add_op("view.lock", "view.lock {ids, on?}",
           "Locks objects (on:false unlocks): still drawn, but viewport clicks go through them and the gizmo and the "
           "Inspector cannot change them. Agent ops still edit what they name. Editor view only.",
           R"({"op":"view.lock","ids":"$sel","on":true})", run_lock);
    ReadKindDef view;
    view.kind        = "view";
    view.signature   = "view {}";
    view.summary     = "The editor's view state: how many objects are hidden and locked, whether isolate is on, and the first 100 "
                       "of each as handles.";
    view.examples    = {R"({"k":"view"})"};
    view.main_thread = true;
    view.run         = read_view;
    register_read_kind(std::move(view));
    return true;
}();

}  // namespace
}  // namespace echo::agent

// ec_read needs and op needs.fix (FW design 2.1): what each object needs to work, evaluated with the same context
// and the same cached Export-intent findings as the Problems list, so the two agree on every OBJ.NEED.
#include <optional>
#include <echo/persistence/minted_name.hpp>
#include <span>
#include <string>
#include <vector>

#include <echo/document-model/document.hpp>

#include <ui/finding_producers.hpp>
#include <ui/object_needs.hpp>
#include <ui/object_names.hpp>

#include "content.hpp"
#include "op_registry.hpp"
#include "row_source.hpp"

namespace echo::agent {

using NeedContextFn = ui::needs::NeedContext (*)(const model::Document&, const ui::ProducerContext&,
                                                 std::span<const ui::PreflightFinding> existing, const ui::ActorFindingIndex*);

// needs_wiring.cpp installs these: the registry loaded and its census kept in step with object_kinds(), the load
// refusals, and the NeedContext every consumer builds. They need the Shell this library cannot see, so a headless rig
// leaves them unset: the needs read and needs.fix then refuse, and create lists no needs.
void set_needs_hooks(void (*refresh)(), std::span<const Diagnostic> (*load_errors)(), NeedContextFn context);

// Called by create {from:{kind}} (ops_components.cpp, FWR-26): adds {"needs":[{object, needs:[...]}]} for every
// object the create added to its value_json, evaluated as the Problems list evaluates them.
void attach_created_needs(OpContext&, OpResult&);

namespace {

namespace needs = ui::needs;

struct NeedsHooks {
    void (*refresh)()                            = nullptr;
    std::span<const Diagnostic> (*load_errors)() = nullptr;
    NeedContextFn context                        = nullptr;
};
NeedsHooks g_hooks;

bool hooks_installed() { return g_hooks.refresh != nullptr && g_hooks.load_errors != nullptr && g_hooks.context != nullptr; }

constexpr const char* kNoNeedsHost = "object needs are not available in this host (the editor installs them)";

const char* state_name(needs::NeedState s) {
    switch (s) {
        case needs::NeedState::Met: return "met";
        case needs::NeedState::Unmet: return "unmet";
        case needs::NeedState::Unknown: break;
    }
    return "unknown";
}

const char* fix_name(needs::FixKind f) {
    switch (f) {
        case needs::FixKind::AddComponent: return "add-component";
        case needs::FixKind::SetDefault: return "set-default";
        case needs::FixKind::Pick: return "pick";
        case needs::FixKind::PlaceKit: return "place-kit";
        case needs::FixKind::AttachGraph: return "attach-graph";
        case needs::FixKind::OpenPanel: return "open-panel";
        case needs::FixKind::None: break;
    }
    return "none";
}

// The evaluation inputs, built once per read or create: the session's producer context and one Export-intent run.
struct Evaluation {
    std::vector<ui::PreflightFinding> existing;
    ui::ActorFindingIndex             index;
    ui::ProducerContext               session;
    needs::NeedContext                ctx;

    explicit Evaluation(const ui::EditorController& c)
        : existing((g_hooks.refresh(), preflight_findings(c, ui::PreflightIntent::Export))),
          index(existing),
          session(ui::producer_context(c)),
          ctx(g_hooks.context(c.document(), session, existing, &index)) {}
};

Json needs_of(const needs::NeedContext& ctx, const model::Actor& actor, std::string_view where, bool* any) {
    Json list = Json::array();
    for (const needs::NeedResult& r : needs::evaluate(needs::editor_registry(), ctx, actor)) {
        const bool wanted = where == "any" || where == state_name(r.state);
        if (!wanted) continue;
        Json row = Json::object();
        row.set("need", r.rule->id);
        row.set("code", needs::finding_code(*r.rule));
        row.set("state", std::string(state_name(r.state)));
        row.set("sentence", r.rule->sentence);
        if (!r.detail.empty()) row.set("detail", r.detail);
        row.set("fix", std::string(fix_name(r.rule->fix)));
        if (r.rule->fix == needs::FixKind::Pick) row.set("pick", r.rule->fix_arg);
        if (!r.existing_codes.empty()) {
            Json covered = Json::array();
            for (const std::string& code : r.existing_codes) covered.push(Json(code));
            row.set("covered_by", std::move(covered));
        }
        list.push(std::move(row));
    }
    *any = list.size() > 0;
    return list;
}

Json object_row(const needs::NeedContext& ctx, const model::Actor& actor, std::string_view where, bool* any) {
    Json row = Json::object();
    row.set("object", handle_of(actor));
    row.set("name", ui::shown_object_name(actor));
    row.set("needs", needs_of(ctx, actor, where, any));
    return row;
}

Result<std::string> read_needs(const ReadContext& rc, const Json& args) {
    const ui::EditorController& c = *rc.shell;
    if (!c.session().is_open()) return Result<std::string>(std::vector<Diagnostic>{agent_error("E_NO_LEVEL", "No level is open")});
    if (!hooks_installed()) return Result<std::string>(std::vector<Diagnostic>{agent_error("E_UNAVAILABLE", std::string("needs: ") + kNoNeedsHost)});
    const std::string where = args["where"].is_string() ? args["where"].as_string() : (args["ids"].is_array() ? "any" : "unmet");
    if (where != "any" && where != "met" && where != "unmet" && where != "unknown") {
        return Result<std::string>(std::vector<Diagnostic>{agent_error("E_ARGS", "needs: where is any, met, unmet or unknown")});
    }
    const u64 max = args["max"].is_number() ? static_cast<u64>(args["max"].as_number()) : 200;
    const model::Document& doc = c.document();
    std::vector<const model::Actor*> actors;
    if (args["ids"].is_array()) {
        std::vector<std::string> handles;
        for (std::size_t i = 0; i < args["ids"].size(); ++i) handles.push_back(args["ids"][i].as_string());
        for (ActorId id : actors_of_handles(doc, handles)) {
            if (const model::Actor* a = model::find_actor(doc, id)) actors.push_back(a);
        }
        if (actors.size() != handles.size()) {
            return Result<std::string>(std::vector<Diagnostic>{agent_error("E_NOT_FOUND", "needs: an id names no object in the level; ec_read find lists them")});
        }
    } else {
        for (const model::Actor& a : doc.actors) actors.push_back(&a);
    }
    const Evaluation eval(c);
    Json list = Json::array();
    u64 matched = 0;
    for (const model::Actor* a : actors) {
        bool any = false;
        Json row = object_row(eval.ctx, *a, where, &any);
        if (!any) continue;
        if (++matched <= max) list.push(std::move(row));
    }
    Json out = Json::object();
    out.set("where", where);
    out.set("census_ready", needs::editor_registry().census_ready());
    out.set("objects", matched);
    out.set("truncated", matched > max);
    out.set("rows", std::move(list));
    if (const std::span<const Diagnostic> errors = g_hooks.load_errors(); !errors.empty()) {
        Json refused = Json::array();
        for (const Diagnostic& d : errors) refused.push(Json(d.code + ": " + d.message));
        out.set("load_errors", std::move(refused));
    }
    return out.dump();
}

Status check_fix_args(const OpContext&, const Json& args) {
    if (!args["need"].is_string() || args["need"].as_string().empty()) {
        return Status(std::vector<Diagnostic>{agent_error("E_ARGS", "needs.fix: `need` is a need id from ec_read needs, e.g. \"KILL.DPS\"")});
    }
    if (!args["id"].is_string() && !args["ids"].is_array()) {
        return Status(std::vector<Diagnostic>{agent_error("E_ARGS", "needs.fix: name the objects with `id` or `ids`")});
    }
    if (!args["value"].is_null() && !args["value"].is_string()) {
        return Status(std::vector<Diagnostic>{agent_error("E_ARGS", "needs.fix: `value` is text: an event, \"actor:<nodeid>\", a sound or \"x,y,z\"")});
    }
    return {};
}

Result<OpResult> run_fix(OpContext& ctx, const Json& args) {
    if (!hooks_installed()) return failed("E_UNAVAILABLE", std::string("needs.fix: ") + kNoNeedsHost);
    const Json& ids = args["ids"].is_array() ? args["ids"] : args["id"];
    Result<std::vector<std::string>> targets = resolve_targets(ctx, ids);
    if (!targets.ok()) return failed_from(targets);
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);
    std::optional<std::string> picked;
    if (args["value"].is_string()) picked = args["value"].as_string();
    std::string code = args["need"].as_string();
    if (!code.starts_with("OBJ.NEED.")) code = "OBJ.NEED." + code;
    g_hooks.refresh();
    const Status status = needs::apply_need_fix_by_code(ctx.shell, code, live.value(), std::move(picked), false);
    for (const Diagnostic& d : status.diagnostics()) {
        if (d.code == "OBJ.NEED.VALUE") return failed("E_ARGS", "needs.fix: " + d.message);
    }
    OpResult result;
    for (ActorId id : live.value()) {
        if (const model::Actor* a = model::find_actor(ctx.shell.document(), id)) result.changed.push_back(handle_of(*a));
    }
    return settle(status, std::move(result));
}

const bool registered = [] {
    ReadKindDef kind;
    kind.kind        = "needs";
    kind.signature   = "needs {ids?:[handle] | where?:any|met|unmet|unknown, max?}";
    kind.summary     = "What each object needs to work (Details checklist and Check map's OBJ.NEED rows, evaluated the "
                       "same way): each need's state, the missing thing by name, its fix (needs.fix applies it) and the built-in "
                       "findings that already cover it. Default: every object with an unmet need.";
    kind.examples    = {R"({"k":"needs"})", R"({"k":"needs","ids":["o12"],"where":"any"})"};
    kind.main_thread = true;
    kind.run         = read_needs;
    register_read_kind(std::move(kind));

    OpDef fix;
    fix.name      = "needs.fix";
    fix.signature = "needs.fix {id | ids, need, value?}";
    fix.summary   = "Fixes one need on one or many objects as one undo step, refusing the whole step if any object refuses. A pick "
                    "need takes `value` (an event, \"actor:<nodeid>\", a sound or \"x,y,z\"); open-panel and attach-graph needs are "
                    "fixed by hand.";
    fix.examples  = {R"({"op":"needs.fix","ids":["o3","o4"],"need":"KILL.DPS"})", R"({"op":"needs.fix","id":"o7","need":"GOAL.TEAM","value":"Orange"})"};
    fix.check     = check_fix_args;
    fix.run       = run_fix;
    register_op(std::move(fix));
    return true;
}();

}  // namespace

void set_needs_hooks(void (*refresh)(), std::span<const Diagnostic> (*load_errors)(), NeedContextFn context) {
    g_hooks = NeedsHooks{refresh, load_errors, context};
}

void attach_created_needs(OpContext& ctx, OpResult& result) {
    if (result.added.empty() || !hooks_installed()) return;
    const model::Document& doc = ctx.shell.document();
    const Evaluation eval(ctx.shell);
    Json list = Json::array();
    for (const KeyText& added : result.added) {
        const std::optional<std::string> handle = object_handle(added);
        const std::optional<ActorId> id = handle ? actor_of_handle(doc, *handle) : std::nullopt;
        const model::Actor* actor = id ? model::find_actor(doc, *id) : nullptr;
        if (actor == nullptr) continue;
        bool any = false;
        list.push(object_row(eval.ctx, *actor, "any", &any));
    }
    std::optional<Json> value = result.value_json ? Json::parse(*result.value_json) : std::optional<Json>(Json::object());
    if (!value || !value->is_object()) {
        result.warnings.push_back("create: the object's needs are not listed (the result is not an object); ec_read needs lists them");
        return;
    }
    value->set("needs", std::move(list));
    result.value_json = value->dump();
}

}  // namespace echo::agent

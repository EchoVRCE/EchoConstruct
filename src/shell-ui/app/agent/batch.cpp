// ec_edit: the batch engine (MCP_DESIGN 8). One call runs its ops inside one BatchScope, so it is one History step;
// a failing op (atomic), a failing guard, a cancel and a dry run roll the scope back. The Bridge drives EditRun in
// slices across frames when a call is over the unsplit budget (8.7).

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>
#include <set>
#include <thread>

#include <ui/finding_text.hpp>
#include <ui/fix_catalog.hpp>
#include <ui/preflight.hpp>
#include <ui/stock_scripts.hpp>

#include "content.hpp"
#include "cost_model.hpp"
#include "json_util.hpp"
#include "op_registry.hpp"
#include "row_source.hpp"
#include "script_graphs.hpp"
#include "tools.hpp"

namespace echo::agent {

Json read_entry(Bridge&, const mcp::CallContext&, const SceneSnapshot&, const Json& entry, bool on_main_thread);   // tools.cpp

namespace {

constexpr std::size_t kSummaryHandles = 50;
constexpr std::size_t kTopIssues      = 3;
constexpr std::size_t kIssueChars     = 100;
constexpr std::size_t kKeptPlans      = 32;

mcp::ToolResult reply(const Json& out) { return {false, out.dump(), {}}; }

mcp::ToolResult refusal(const Diagnostic& d) { return mcp::tool_error(d.code, d.message); }

Json handles_json(const std::vector<KeyText>& handles, std::size_t cap = static_cast<std::size_t>(-1)) {
    Json out = Json::array();
    for (std::size_t i = 0; i < handles.size() && i < cap; ++i) out.push(id_json(handles[i]));
    return out;
}

Json texts_json(const std::vector<std::string>& texts) {
    Json out = Json::array();
    for (const std::string& t : texts) out.push(t);
    return out;
}

Json error_json(std::span<const Diagnostic> diags) {
    Json e = Json::object();
    for (const Diagnostic& d : diags) {
        if (d.severity != Severity::Blocking) continue;
        e.set("code", d.code);
        e.set("message", d.message);
        if (!d.call.empty()) e.set("call", Json::parse(d.call).value_or(Json()));
        return e;
    }
    e.set("code", diags.empty() ? std::string("E_FAILED") : diags.front().code);
    e.set("message", diags.empty() ? std::string("The op failed") : diags.front().message);
    return e;
}

// Every "$name" in an op (outside its own `as`), reduced to the bound name.
void collect_refs(const Json& j, std::vector<std::string>& out, bool top = true) {
    if (j.is_string()) {
        const std::string& s = j.as_string();
        if (s.size() > 1 && s[0] == '$') out.push_back(s.substr(1, s.find_first_of(".[") == std::string::npos ? std::string::npos : s.find_first_of(".[") - 1));
    } else if (j.is_array()) {
        for (const Json& v : j.items()) collect_refs(v, out, false);
    } else if (j.is_object()) {
        for (std::size_t i = 0; i < j.size(); ++i) {
            if (top && j.keys()[i] == "as") continue;
            collect_refs(j.items()[i], out, false);
        }
    }
}

std::string bound_name(const Json& as) {
    const std::string& s = as.as_string();
    return s.starts_with("$") ? s.substr(1) : s;
}

using IssueCounts = std::map<std::string, int>;

std::string issue_key(const model::ValidationIssue& i) { return i.code + '\x1f' + i.message; }

IssueCounts issue_counts(const ui::EditorController& c) {
    IssueCounts counts;
    for (const model::ValidationIssue& i : c.validation().issues()) ++counts[issue_key(i)];
    return counts;
}

std::vector<const model::ValidationIssue*> new_issues(const ui::EditorController& c, IssueCounts before) {
    std::vector<const model::ValidationIssue*> out;
    for (const model::ValidationIssue& i : c.validation().issues()) {
        int& left = before[issue_key(i)];
        if (left > 0) --left;
        else out.push_back(&i);
    }
    return out;
}

std::string problem_subject(const ui::PreflightFinding& f, const model::Document& doc) {
    std::string subject;
    std::size_t gone = 0;
    for (ActorId id : f.actors) {
        const model::Actor* a = model::find_actor(doc, id);
        if (a == nullptr) {
            ++gone;
            continue;
        }
        if (!subject.empty()) subject += ", ";
        subject += handle_of(*a);
    }
    if (gone > 0) subject += (subject.empty() ? "" : ", ") + std::to_string(gone) + " deleted object" + (gone == 1 ? "" : "s");
    if (!f.graph.empty()) {
        if (!subject.empty()) subject += "; ";
        subject += "script '" + ui::graph_display_name(doc, f.graph) + "'";
        if (f.node != 0) subject += " node " + std::to_string(f.node);
    }
    return subject;
}

// The Problems list's Export rows, the source the Export gate refuses on: each blocking row in full, the rest counted.
// ui::preflight runs the script proof and the material and visibility checks, too slow for every edit, so only
// validate:"full" runs it.
Json export_problems(const ui::EditorController& c, bool run) {
    Json out = Json::object();
    out.set("checked", run);
    if (!run) {
        out.set("why", std::string("the Problems check is not run on every edit; validate:\"full\" or ec_read problems {intent:\"export\"} runs it"));
        return out;
    }
    std::size_t warnings = 0, notes = 0, acknowledge = 0;
    Json blocking = Json::array();
    for (const ui::PreflightFinding& f : problem_rows(c, ui::PreflightIntent::Export)) {
        if (ui::blocks(f)) {
            Json row = Json::object();
            row.set("code", f.code);
            row.set("message", f.message);
            if (std::string subject = problem_subject(f, c.document()); !subject.empty()) row.set("subject", std::move(subject));
            blocking.push(std::move(row));
            continue;
        }
        if (f.acknowledge) ++acknowledge;
        (f.severity == Severity::Warning ? warnings : notes) += 1;
    }
    out.set("stops", blocking.size() > 0);
    out.set("blocking", std::move(blocking));
    out.set("warnings", static_cast<u64>(warnings));
    out.set("notes", static_cast<u64>(notes));
    out.set("acknowledge", static_cast<u64>(acknowledge));
    return out;
}

// "<=8", ">=2", "<3", ">0", "==4", "4" or a number.
bool count_matches(const Json& want, std::size_t got) {
    if (want.is_number()) return static_cast<double>(got) == want.as_number();
    const std::string& s = want.as_string();
    std::size_t skip = 0;
    std::string op   = "==";
    for (const char* prefix : {"<=", ">=", "==", "<", ">"}) {
        if (s.starts_with(prefix)) {
            op   = prefix;
            skip = op.size();
            break;
        }
    }
    double n = 0;
    try {
        n = std::stod(s.substr(skip));
    } catch (...) {
        return false;
    }
    const double g = static_cast<double>(got);
    if (op == "<=") return g <= n;
    if (op == ">=") return g >= n;
    if (op == "<") return g < n;
    if (op == ">") return g > n;
    return g == n;
}

Json metres(f32 m) { return Json(std::round(static_cast<double>(m) * 1000.0) / 1000.0); }

Json want_text(const Json& want) { return want.is_number() ? Json(want.dump()) : want; }

// M2: a guard key the engine does not evaluate refuses the call, so no check ever passes unexamined.
std::optional<std::string> unevaluated_guard(const Json& guard, const Json& select) {
    if (!guard.is_object()) return guard.is_null() ? std::nullopt : std::optional<std::string>("guard is an object");
    for (const std::string& key : guard.keys()) {
        if (key == "require_proof" && guard[key].as_string() != "proven") return "guard.require_proof takes \"proven\"";
        if (key != "max_new_errors" && key != "expect" && key != "max_residual_m" && key != "require_proof") return "guard." + key + " is not a guard check";
    }
    const Json& expect = guard["expect"];
    for (const std::string& key : expect.keys()) {
        if (key != "added" && key != "changed" && key != "removed" && key != "resolved") return "guard.expect." + key + " is not a guard check";
    }
    for (const std::string& name : expect["resolved"].keys()) {
        if (select.find(name) == nullptr) return "guard.expect.resolved." + name + " names no selector in `select`";
    }
    return std::nullopt;
}

struct Totals {
    std::vector<KeyText> added, changed, removed;
};

Json predicted_json(const Totals& t) {
    Json p = Json::object();
    p.set("added", handles_json(t.added, kSummaryHandles));
    p.set("changed", handles_json(t.changed, kSummaryHandles));
    p.set("removed", handles_json(t.removed, kSummaryHandles));
    Json counts = Json::object();
    counts.set("added", static_cast<u64>(t.added.size()));
    counts.set("changed", static_cast<u64>(t.changed.size()));
    counts.set("removed", static_cast<u64>(t.removed.size()));
    p.set("counts", std::move(counts));
    return p;
}

Json ver_json(const Bridge& b, DocVer v) {
    Json j = Json::object();
    j.set("gen", v.gen);
    j.set("ver", v.ver);
    if (std::string map = b.map_of(v.gen); !map.empty()) j.set("map", std::move(map));
    return j;
}

}  // namespace

struct EditRun::State {
    Bridge&               b;
    ui::EditorController& c;
    Json                  args;
    std::vector<Json>         op_list;
    std::vector<const OpDef*> defs;
    std::vector<std::string>  cost_keys;
    std::vector<double>       estimates;
    double                    estimate_ms{};
    bool                      dry_run{};
    bool                      atomic{true};
    std::string               label;
    std::string               mode;
    bool                      proof_summary{};
    std::map<std::string, std::shared_ptr<const script::AuthoredGraph>, std::less<>> graphs_before;   // proof_summary's baseline

    std::shared_ptr<const SceneSnapshot> before;
    IssueCounts                          issues_before;
    Handles                              handles;
    std::optional<ui::BatchScope>        scope;
    std::unique_ptr<OpContext>           ctx;
    bool                                 open{};   // begin_batch ran and the batch is not closed yet
    bool                                 sliced{};
    bool                                 unwinding{};
    u32                                  first_new_resource{};
    double                               stage_reserve_ms{CostModel::kSliceMs};   // the slowest staging seen
    std::vector<Bridge::SliceCost>       slices;

    Totals                   totals;
    Json                     per_op = Json::array();
    std::optional<size_t>    failed_op;
    Json                     failure;
    std::size_t              applied{};
    std::size_t              next{};
    std::optional<f32>       residual_m;
    std::set<std::string>    overrun_logged;

    // The layout is diffed against the state after the call's own ops, so it compiles when the run reaches them.
    std::size_t               explicit_ops{};
    bool                      layout_pending{};
    std::vector<Json>         call_ops;    // before the layout compiled: a replay starts from these
    std::vector<const OpDef*> call_defs;
    // atomic:false: an op that fails after writing part of its work (an array's sixth copy) leaves no trace. The
    // batch rolls back and replays without it, as replaying is the only exact undo inside the one History step.
    std::map<std::size_t, Json>    failed_partway;
    bool                           replay_requested{};
    bool                           replay_unwinding{};
    bool                           replayed{};
    std::optional<mcp::ToolResult> refused;   // the layout failed to compile mid-run
    // Where each run op's commands start in the batch, so a rollback reverts whole ops by their charge.
    struct OpMark {
        std::size_t commands_before{};
        double      estimate_ms{};
    };
    std::vector<OpMark> marks;

    // Reverts whole ops newest first under the rule step() applies them by: a heavy op alone, at most 16 ms
    // charged per frame. True once the scope is closed.
    bool revert_slice(double budget_ms) {
        const auto        start = std::chrono::steady_clock::now();
        Bridge::SliceCost slice;
        slice.undo            = true;
        const double frame_ms = std::max(budget_ms, CostModel::kHeavyMs);
        std::size_t  keep     = 0;
        while (!marks.empty()) {
            const OpMark top = marks.back();
            if (slice.ops > 0 && slice.estimate_ms + top.estimate_ms > frame_ms) break;
            marks.pop_back();
            keep = top.commands_before;
            ++slice.ops;
            slice.estimate_ms += top.estimate_ms;
            if (top.estimate_ms >= CostModel::kSliceMs) ++slice.heavy;
            if (slice.estimate_ms >= budget_ms) break;
        }
        if (marks.empty()) keep = 0;
        const bool closed = scope->unwind_to(keep);
        slice.ms          = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        slices.push_back(slice);
        return closed;
    }

    void close_rolled_back() {
        if (sliced && !g_mutant_rollback_in_one_frame) {
            unwinding = true;
            return;
        }
        scope->rollback();
        b.end_batch(scope->map_replaced());
        open = false;
    }
    bool unwind(double budget_ms) {
        if (!revert_slice(budget_ms)) return false;
        b.end_batch(scope->map_replaced());
        open      = false;
        unwinding = false;
        return true;
    }
    mcp::ToolResult refuse(std::span<const Diagnostic> diags) {
        close_rolled_back();
        const Json e = error_json(diags);
        return mcp::tool_error(e["code"].as_string(), e["message"].as_string());
    }
    void estimate_all();
    void insert_ops(std::size_t at, std::vector<Json>& compiled);
    bool compile_pending_layout();
    bool skip_failed_partway(std::size_t i);
    bool waits(std::size_t i) const;   // the op's worker is not done yet
    void run_op(std::size_t i);
    void begin_replay();
    void restart();
};

void EditRun::State::estimate_all() {
    cost_keys.clear();
    estimates.clear();
    estimate_ms = 0;
    for (std::size_t i = 0; i < op_list.size(); ++i) {
        cost_keys.push_back(cost_key(op_list[i]));
        estimates.push_back(b.costs().estimate(cost_keys.back(), defs[i]->cost_ms));
        estimate_ms += estimates.back();
    }
}

void EditRun::State::insert_ops(std::size_t at, std::vector<Json>& compiled) {
    for (std::size_t k = 0; k < compiled.size(); ++k) {
        const auto   pos = static_cast<std::ptrdiff_t>(at + k);
        const OpDef* def = find_op(compiled[k]["op"].as_string());
        cost_keys.insert(cost_keys.begin() + pos, cost_key(compiled[k]));
        estimates.insert(estimates.begin() + pos, b.costs().estimate(cost_keys[at + k], def->cost_ms));
        estimate_ms += estimates[at + k];
        defs.insert(defs.begin() + pos, def);
        op_list.insert(op_list.begin() + pos, std::move(compiled[k]));
    }
}

bool EditRun::State::compile_pending_layout() {
    layout_pending                     = false;
    Result<std::vector<Json>> compiled = compile_layout(*ctx, args["layout"]);
    if (!compiled.ok()) {
        refused = refuse(compiled.diagnostics());
        return false;
    }
    insert_ops(next, compiled.value());
    return true;
}

bool EditRun::State::skip_failed_partway(std::size_t i) {
    const auto skipped = failed_partway.find(i);
    if (skipped == failed_partway.end()) return false;
    Json row = Json::object();
    row.set("i", static_cast<u64>(i));
    row.set("op", defs[i]->name);
    row.set("ok", false);
    row.set("error", skipped->second);
    per_op.push(std::move(row));
    if (op_list[i]["as"].is_string()) handles.failed.insert(bound_name(op_list[i]["as"]));
    return true;
}

void EditRun::State::begin_replay() {
    replay_requested = false;
    replayed         = true;
    if (sliced && !g_mutant_rollback_in_one_frame) {
        replay_unwinding = true;
        return;
    }
    scope->rollback();
    restart();
}

void EditRun::State::restart() {
    scope.reset();
    scope.emplace(c, label, !b.user_edit() || dry_run);
    handles.bound.clear();
    handles.failed.clear();
    handles.resolved.clear();
    handles.keys.clear();
    ctx->current_.reset();
    ctx->current_at_          = static_cast<std::size_t>(-1);
    ctx->deltas_at_           = 0;
    ctx->changes_since_before = {};
    op_list                   = call_ops;
    defs                      = call_defs;
    estimate_all();
    layout_pending = args.find("layout") != nullptr;
    totals         = {};
    per_op         = Json::array();
    applied        = 0;
    next           = 0;
    residual_m.reset();
    marks.clear();
}

EditRun::EditRun(Bridge& b) : s_(new State{b, b.controller(), Json::object()}) {}

EditRun::~EditRun() {
    if (!s_->open) return;
    if (s_->sliced) s_->unwind(std::numeric_limits<double>::infinity());
    else s_->close_rolled_back();
}

void                               EditRun::set_sliced() noexcept { s_->sliced = true; }
bool                               EditRun::unwinding() const noexcept { return s_->unwinding; }
bool                               EditRun::unwind(double budget_ms) { return s_->unwind(budget_ms); }
std::span<const Bridge::SliceCost> EditRun::slices() const noexcept { return s_->slices; }

double             EditRun::estimate_ms() const { return s_->estimate_ms; }
bool               EditRun::dry_run() const { return s_->dry_run; }
std::size_t        EditRun::done() const { return s_->next; }
std::size_t        EditRun::total() const { return s_->op_list.size(); }
const std::string& EditRun::label() const { return s_->label; }

std::optional<mcp::ToolResult> EditRun::start(std::string_view args_json) {
    State&                    s = *s_;
    Bridge&                   b = s.b;
    ui::EditorController&     c = s.c;
    std::string               parse_error;
    const std::optional<Json> parsed = Json::parse(args_json, &parse_error);
    if (!parsed) return mcp::tool_error("E_ARGS", "ec_edit arguments are not JSON: " + parse_error);
    if (!c.session().is_open()) return mcp::tool_error("E_NO_LEVEL", "No level is open", "Ask the user to open a level or project.");
    if (c.previewing()) return mcp::retryable_error("E_BUSY", "The user is dragging an object; nothing was applied", "Retry after 500 ms.");

    Json& args = s.args;
    args       = *parsed;
    if (args["apply_plan"].is_string()) {
        const auto plan = b.plans.find(args["apply_plan"].as_string());
        if (plan == b.plans.end()) return mcp::tool_error("E_PLAN_UNKNOWN", "No dry-run plan has that id", "Run the batch with dry_run:true first.");
        if (!(plan->second.second == b.ver())) {
            b.plans.erase(plan);
            return mcp::tool_error("E_PLAN_STALE", "The level changed since the plan was made", "Dry-run again.");
        }
        args = *Json::parse(plan->second.first);
        args.set("dry_run", false);
        b.plans.erase(plan);
    }
    if (args["if_gen"].is_number() && static_cast<u64>(args["if_gen"].as_number()) != b.ver().gen) {
        return mcp::tool_error("E_MAP_CHANGED", "the open map changed: gen " + std::to_string(b.ver().gen) + ", the call expected " +
                                                    args["if_gen"].dump() + "; nothing was applied",
                               "The user opened another level or project; read scene summary again before editing.");
    }
    if (args["if_version"].is_number() && static_cast<u64>(args["if_version"].as_number()) != b.ver().ver) {
        return mcp::tool_error("E_STALE_VERSION", "current ver " + std::to_string(b.ver().ver) + "; the call expected " + args["if_version"].dump(),
                               "Read again, then retry with the current ver.");
    }
    std::optional<std::string> why = unevaluated_guard(args["guard"], args["select"]);
    const bool builds_mode = std::ranges::any_of(args["ops"].items(), [](const Json& op) { return op["op"].as_string() == "mode.build"; });
    if (!why && args["guard"].is_object() && args["guard"].find("require_proof") && !args.find("graphs") && !builds_mode) {
        why = "guard.require_proof checks the verdicts of graphs entries and mode.build, and this call has neither";
    }
    if (why) {
        return mcp::tool_error("E_GUARD_UNKNOWN", *why + "; nothing ran", "The checks are max_new_errors and expect.{added,changed,removed,resolved}.");
    }
    if (args.find("graphs") && !graphs_compiler()) return mcp::tool_error("E_NOT_IMPLEMENTED", "graphs unavailable: script graphs have not landed yet");

    std::vector<Json>&         op_list = s.op_list;
    std::vector<const OpDef*>& defs    = s.defs;
    op_list.assign(args["ops"].items().begin(), args["ops"].items().end());
    if (op_list.empty() && !args.find("graphs") && !args.find("layout")) return mcp::tool_error("E_ARGS", "ec_edit needs ops, layout or graphs");

    // Pre-pass: unknown ops and unbound references refuse the call before anything runs.
    std::set<std::string, std::less<>> bound{"sel"};
    const Json& select = args["select"];
    for (const std::string& name : select.keys()) bound.insert(name);
    for (std::size_t i = 0; i < op_list.size(); ++i) {
        const OpDef* def = find_op(op_list[i]["op"].as_string());
        if (def == nullptr) {
            std::string known;
            for (const OpDef& d : ops()) known += (known.empty() ? "" : ", ") + d.name;
            return mcp::tool_error("E_UNKNOWN_OP", "ops[" + std::to_string(i) + "]: no op \"" + op_list[i]["op"].as_string() + "\"; the ops are " + known);
        }
        std::vector<std::string> refs;
        collect_refs(op_list[i], refs);
        for (const std::string& r : refs) {
            if (!bound.contains(r)) return mcp::tool_error("E_REF_UNBOUND", "ops[" + std::to_string(i) + "]: $" + r + " is not bound by an earlier op's `as`; nothing ran");
        }
        if (op_list[i]["as"].is_string()) bound.insert(bound_name(op_list[i]["as"]));
        defs.push_back(def);
    }
    // It opens another document under the batch: no other op of the call, and no guard, could be rolled back with it.
    const auto reopens = std::ranges::find_if(defs, [](const OpDef* d) { return d->name == "version.restore" || d->name == "share.import"; });
    if (reopens != defs.end() && (op_list.size() > 1 || args.find("graphs") || args.find("layout") || args.find("guard"))) {
        return mcp::tool_error("E_ARGS", (*reopens)->name + " opens the map again, so it is the only op in its call, without a guard; nothing ran",
                               "Call " + (*reopens)->name + " alone, read again, then make the other edits in the next call.");
    }

    s.dry_run = args["dry_run"].as_bool(false);
    s.atomic  = args["atomic"].as_bool(true);
    s.label   = args["label"].is_string() && !args["label"].as_string().empty() ? args["label"].as_string() : "Edit";
    s.mode    = args["return"].is_string() ? args["return"].as_string() : "summary";
    if (const Json& proof = args["proof"]; !proof.is_null() && proof.as_string() != "full" && proof.as_string() != "summary") {
        return mcp::tool_error("E_ARGS", "proof is \"full\" (the default) or \"summary\"; nothing ran");
    }
    s.proof_summary = args["proof"].as_string() == "summary";
    if (s.proof_summary && c.session().graphs()) {
        for (const Json& entry : args["graphs"].items()) {
            const std::string& name = entry["graph"].as_string();
            s.graphs_before.emplace(name, c.session().graphs()->get(name));
        }
    }

    s.before        = b.snapshot();
    for (const model::Resource& r : c.document().resources) s.first_new_resource = std::max(s.first_new_resource, static_cast<u32>(r.id) + 1);
    s.issues_before = issue_counts(c);
    for (std::size_t i = 0; i < select.size(); ++i) s.handles.selectors.emplace(select.keys()[i], select.items()[i]);
    s.handles.selection.assign(c.selection().actors().begin(), c.selection().actors().end());

    b.begin_batch();
    s.open = true;
    s.scope.emplace(c, s.label, !b.user_edit() || s.dry_run);
    s.ctx.reset(new OpContext{c, *s.scope, s.handles, *s.before, s.dry_run});
    s.ctx->deltas = &b.pending_deltas();
    s.ctx->live   = b.live_scene();

    // With no ops of its own, the layout compiles now: an identical spec answers changes:0 with no History step.
    s.explicit_ops = op_list.size();
    std::optional<Result<std::vector<Json>>> layout_now;
    if (args.find("layout") && s.explicit_ops == 0) {
        layout_now = compile_layout(*s.ctx, args["layout"]);
        if (layout_now->ok() && layout_now->value().empty() && !args.find("graphs")) {
            s.close_rolled_back();
            Json out = Json::object();
            out.set("ok", true);
            out.set("changes", 0);
            out.set("ver", ver_json(b, b.ver()));
            return reply(out);
        }
    }

    if (args.find("graphs")) {
        Result<std::vector<Json>> compiled = graphs_compiler()(*s.ctx, args["graphs"]);
        if (!compiled.ok()) return s.refuse(compiled.diagnostics());
        for (Json& op : compiled.value()) {
            const OpDef* def = find_op(op["op"].as_string());
            if (def == nullptr) {
                s.close_rolled_back();
                return mcp::tool_error("E_UNKNOWN_OP", "The graphs compiler produced an unknown op \"" + op["op"].as_string() + "\"");
            }
            defs.push_back(def);
            op_list.push_back(std::move(op));
        }
    }

    s.call_ops  = op_list;
    s.call_defs = defs;
    s.estimate_all();
    s.layout_pending = args.find("layout") != nullptr;
    if (layout_now) {
        if (!layout_now->ok()) return s.refuse(layout_now->diagnostics());
        s.layout_pending = false;
        s.insert_ops(0, layout_now->value());
    }
    // A dry run applies and reverts inside one frame, so no frame ever shows its state. Over the unsplit budget the
    // design answers with a static plan instead (8.6), which is not built: such a dry run still runs in one go.
    if (s.dry_run && 2 * s.estimate_ms > CostModel::kUnsplitMs) {
        char text[160];
        std::snprintf(text, sizeof text, "Agent: dry run %s estimated at %.0f ms runs in one frame (static plans are not built yet)", s.label.c_str(),
                      2 * s.estimate_ms);
        b.log(text, false);
    }
    return std::nullopt;
}

bool EditRun::State::waits(std::size_t i) const {
    if (!defs[i]->ready) return false;
    const Result<Json> op = resolve_values(*ctx, op_list[i]);
    return op.ok() && !defs[i]->ready(*ctx, op.value());
}

void EditRun::State::run_op(std::size_t i) {
    const Json&        op          = op_list[i];
    const OpDef&       def           = *defs[i];
    const std::size_t  deltas_before = b.pending_deltas().size();
    const Result<Json> resolved_op   = resolve_values(*ctx, op);
    Status checked = !resolved_op.ok() ? Status(std::vector<Diagnostic>(resolved_op.diagnostics().begin(), resolved_op.diagnostics().end()))
                     : def.check     ? def.check(*ctx, resolved_op.value())
                                     : Status{};
    Result<OpResult> r = checked.ok() ? def.run(*ctx, resolved_op.value())
                                      : Result<OpResult>(std::vector<Diagnostic>(checked.diagnostics().begin(), checked.diagnostics().end()));
    ++ctx->ops_run;
    // Each op is its own gesture to the controller; the open scope still keeps them in one History step.
    c.session().seal_history();

    Json row = Json::object();
    row.set("i", static_cast<u64>(i));
    row.set("op", def.name);
    row.set("ok", r.ok());
    const std::string as = op["as"].is_string() ? bound_name(op["as"]) : std::string();
    if (!r.ok()) {
        const Json e = error_json(r.diagnostics());
        row.set("error", e);
        per_op.push(std::move(row));
        if (atomic) {
            failed_op = i;
            failure   = e;
            return;
        }
        if (b.pending_deltas().size() != deltas_before && !g_mutant_partial_keeps_writes) {
            failed_partway.emplace(i, e);
            replay_requested = true;
            return;
        }
        if (!as.empty()) handles.failed.insert(as);
        return;
    }
    ++applied;
    const OpResult& res = r.value();
    row.set("added", handles_json(res.added));
    row.set("changed", handles_json(res.changed));
    row.set("removed", handles_json(res.removed));
    if (res.resolved) row.set("resolved", static_cast<u64>(*res.resolved));
    if (res.residual_m) {
        row.set("residual_m", metres(*res.residual_m));
        residual_m = std::max(residual_m.value_or(0.f), *res.residual_m);
    }
    if (!res.warnings.empty()) row.set("warnings", texts_json(res.warnings));
    if (res.value_json) {
        if (std::optional<Json> v = Json::parse(*res.value_json)) row.set("value", std::move(*v));
    }
    per_op.push(std::move(row));
    totals.added.insert(totals.added.end(), res.added.begin(), res.added.end());
    totals.changed.insert(totals.changed.end(), res.changed.begin(), res.changed.end());
    totals.removed.insert(totals.removed.end(), res.removed.begin(), res.removed.end());
    if (!as.empty()) handles.bound[as] = res;
}

bool EditRun::step(double budget_ms) {
    using Clock = std::chrono::steady_clock;
    const auto ms_since = [](Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); };
    State&     s           = *s_;
    const auto slice_start = Clock::now();
    Bridge::SliceCost slice;
    // The frame also pays for staging the slice's changes at its end.
    const bool   staging = s.sliced && !s.dry_run;
    const double reserve = staging ? s.stage_reserve_ms : 0.0;
    slice.estimate_ms    = reserve;
    const auto done      = [&s] {
        return (s.next >= s.op_list.size() && !s.layout_pending && !s.replay_unwinding) || s.failed_op.has_value() || s.refused.has_value();
    };
    // A replay first reverts the failed pass, a slice's worth of commands per frame.
    if (s.replay_unwinding) {
        if (s.revert_slice(budget_ms)) {
            s.replay_unwinding = false;
            s.restart();
        }
        return false;
    }
    // An unsliced run (a dry run) has no frame to stay inside.
    const double frame_ms = std::max(budget_ms, CostModel::kHeavyMs);
    for (;;) {
        if (s.layout_pending && s.next == s.explicit_ops && !s.compile_pending_layout()) break;
        if (s.next >= s.op_list.size() || s.failed_op) break;
        const std::size_t i = s.next;
        if (s.skip_failed_partway(i)) {
            ++s.next;
            continue;
        }
        // A heavy op runs alone, and no op starts that would carry the frame past 16 ms, by the cost model's
        // charge (machine-independent) or by the clock.
        if (slice.ops > 0 && (s.estimates[i] > frame_ms || slice.estimate_ms + s.estimates[i] > frame_ms ||
                              ms_since(slice_start) + reserve + s.estimates[i] > frame_ms))
            break;
        if (s.waits(i)) break;
        const auto op_start = Clock::now();
        s.marks.push_back({s.scope->commands(), s.estimates[i]});
        s.run_op(i);
        ++s.next;
        ++slice.ops;
        if (s.estimates[i] >= CostModel::kSliceMs) ++slice.heavy;
        slice.estimate_ms += s.estimates[i];
        const double ms = ms_since(op_start);
        s.b.costs().record(s.cost_keys[i], ms);
        if (s.replay_requested) {
            s.begin_replay();
            if (s.replay_unwinding) break;
            continue;
        }
        if (ms > frame_ms) {
            if (s.overrun_logged.insert(s.cost_keys[i]).second) {
                char text[160];
                std::snprintf(text, sizeof text, "Agent: heavy op %s took %.1f ms (ends its frame's slice)", s.cost_keys[i].c_str(), ms);
                s.b.log(text, false);
            }
            break;
        }
        if (ms > 2 * s.estimates[i] && s.overrun_logged.insert(s.cost_keys[i]).second) {
            char text[160];
            std::snprintf(text, sizeof text, "Agent: %s took %.1f ms, estimated %.1f ms; its cost record is updated", s.cost_keys[i].c_str(), ms, s.estimates[i]);
            s.b.log(text, false);
        }
        if (slice.estimate_ms >= budget_ms || ms_since(slice_start) >= budget_ms) break;
    }
    // Staging this slice's changes into the batch-local snapshot now keeps the commit frame O(1).
    if (staging && !s.replay_unwinding && !s.refused && !s.scope->map_replaced()) {
        const auto stage_start = Clock::now();
        s.ctx->current();
        slice.stage_ms     = ms_since(stage_start);
        s.stage_reserve_ms = std::max(s.stage_reserve_ms, slice.stage_ms);
    }
    slice.ms = ms_since(slice_start);
    s.slices.push_back(slice);
    return done();
}

mcp::ToolResult EditRun::cancel() {
    State& s = *s_;
    if (s.open) s.close_rolled_back();
    Json out = Json::object();
    out.set("ok", false);
    out.set("cancelled", true);
    out.set("applied", 0);
    out.set("doc_unchanged", true);
    s.b.log("Agent: " + s.label + " cancelled after " + std::to_string(s.next) + " of " + std::to_string(s.op_list.size()) + " ops, rolled back", false);
    return {true, out.dump(), {}};
}

mcp::ToolResult EditRun::finish() {
    State&                s       = *s_;
    Bridge&               b       = s.b;
    ui::EditorController& c       = s.c;
    const Json&           args    = s.args;
    const std::string&    label   = s.label;
    const std::string&    mode    = s.mode;
    Totals&               totals  = s.totals;
    Handles&              handles = s.handles;
    if (s.refused) return std::move(*s.refused);
    ui::BatchScope& scope = *s.scope;

    Json out = Json::object();
    if (s.failed_op && !(g_mutant_failed_slice_commits && s.sliced)) {
        s.close_rolled_back();
        out.set("ok", false);
        out.set("failed_op", static_cast<u64>(*s.failed_op));
        out.set("error", s.failure);
        out.set("applied", 0);
        out.set("doc_unchanged", !scope.map_replaced());
        if (mode == "full") out.set("ops", std::move(s.per_op));
        b.log("Agent: " + label + " failed at op " + std::to_string(*s.failed_op) + " (" + s.failure["code"].as_string() +
                  (scope.map_replaced() ? "), and the map was closed" : "), rolled back"),
              false);
        return {true, out.dump(), {}};
    }

    // Each edited graph's compile verdict; its refusals count as new errors for the guard.
    std::size_t graph_errors = 0;
    if (args.find("graphs") && graphs_verdicts()) {
        Json verdicts = graphs_verdicts()(*s.ctx, args["graphs"]);
        for (const Json& v : verdicts.items()) {
            if (v.find("compile") && !v["compile"]["ok"].as_bool()) graph_errors += std::max<std::size_t>(1, v["compile"]["refusals"].size());
        }
        out.set("graphs", std::move(verdicts));
    }
    Json guard_failed = Json::array();
    if (const Json& guard = args["guard"]; guard.is_object()) {
        const Json& expect = guard["expect"];
        const std::pair<const char*, const std::vector<KeyText>*> counted[] = {
            {"added", &totals.added}, {"changed", &totals.changed}, {"removed", &totals.removed}};
        for (const auto& [key, list] : counted) {
            if (expect.find(key) == nullptr || count_matches(expect[key], list->size())) continue;
            Json f = Json::object();
            f.set("check", std::string("expect.") + key);
            f.set("wanted", want_text(expect[key]));
            f.set("got", static_cast<u64>(list->size()));
            guard_failed.push(std::move(f));
        }
        const Json& resolved = expect["resolved"];
        for (std::size_t k = 0; k < resolved.keys().size() && !g_mutant_guard_skips_resolved; ++k) {
            const std::string& name = resolved.keys()[k];
            const Json&        want = resolved.items()[k];
            const auto         got  = handles.resolved.find(name);
            if (got != handles.resolved.end() && count_matches(want, got->second)) continue;
            Json f = Json::object();
            f.set("check", "expect.resolved." + name);
            f.set("wanted", want_text(want));
            f.set("got", got == handles.resolved.end() ? Json("not evaluated: no op used $" + name) : Json(static_cast<u64>(got->second)));
            guard_failed.push(std::move(f));
        }
        if (guard["max_residual_m"].is_number() && s.residual_m.value_or(0.f) > guard["max_residual_m"].as_number()) {
            Json f = Json::object();
            f.set("check", "max_residual_m");
            f.set("wanted", guard["max_residual_m"]);
            f.set("got", metres(*s.residual_m));
            guard_failed.push(std::move(f));
        }
        if (guard["max_new_errors"].is_number()) {
            std::size_t errors = graph_errors;
            for (const model::ValidationIssue* i : new_issues(c, s.issues_before)) errors += i->severity == Severity::Blocking;
            if (static_cast<double>(errors) > guard["max_new_errors"].as_number()) {
                Json f = Json::object();
                f.set("check", "max_new_errors");
                f.set("wanted", guard["max_new_errors"]);
                f.set("got", static_cast<u64>(errors));
                guard_failed.push(std::move(f));
            }
        }
        // A graph entry without a verdict (verify:"none") has no proof to show, so it fails the check too.
        if (guard.find("require_proof") && !g_mutant_proof_guard_ignored) {
            for (const Json& entry : args["graphs"].items()) {
                const std::string& name    = entry["graph"].as_string();
                const Json*        verdict = nullptr;
                for (const Json& v : out["graphs"].items()) {
                    if (v["graph"].as_string() == name) verdict = &v;
                }
                const Json* proof = verdict ? &(*verdict)["compile"]["proof"] : nullptr;
                if (proof && (*proof)["tier"].as_string() == "proven") continue;
                Json f = Json::object();
                f.set("check", "require_proof");
                f.set("code", "E_PROOF_GAP");
                f.set("graph", name);
                f.set("wanted", "proven");
                f.set("got", proof ? (*proof)["tier"] : Json("no verdict: verify is none"));
                if (proof) f.set("gaps", (*proof)["unchecked"]);
                guard_failed.push(std::move(f));
            }
            for (const Json& row : s.per_op.items()) {
                if (row["op"].as_string() != "mode.build" || !row.find("value")) continue;
                const Json& proof = row["value"]["proof"];
                if (proof["tier"].as_string() == "proven") continue;
                Json f = Json::object();
                f.set("check", "require_proof");
                f.set("code", "E_PROOF_GAP");
                f.set("op", "mode.build");
                f.set("wanted", "proven");
                f.set("got", proof["tier"]);
                f.set("gaps", proof["unchecked"]);
                guard_failed.push(std::move(f));
            }
        }
    }
    // Summarized after the guard, which judges the full proof.
    if (s.proof_summary && out.find("graphs") && c.session().graphs()) {
        Json verdicts = Json::array();
        for (Json v : out["graphs"].items()) {
            const auto before = s.graphs_before.find(v["graph"].as_string());
            const std::shared_ptr<const script::AuthoredGraph> after = c.session().graphs()->get(v["graph"].as_string());
            if (after && v["compile"].find("proof")) {
                Json compile = v["compile"];
                compile.set("proof", summarize_proof(compile["proof"], before == s.graphs_before.end() ? nullptr : before->second.get(), *after));
                v.set("compile", std::move(compile));
            }
            verdicts.push(std::move(v));
        }
        out.set("graphs", std::move(verdicts));
    }
    if (guard_failed.size() > 0) {
        s.close_rolled_back();
        out.set("ok", false);
        out.set("guard_failed", std::move(guard_failed));
        out.set("predicted", predicted_json(totals));
        out.set("doc_unchanged", true);
        b.log("Agent: " + label + " guard failed, rolled back", false);
        return {true, out.dump(), {}};
    }

    if (s.dry_run && !g_mutant_dry_run_commits) {
        s.close_rolled_back();
        static u64 plan_serial = 0;
        char       plan_id[24];
        std::snprintf(plan_id, sizeof plan_id, "plan-%010llu", static_cast<unsigned long long>(++plan_serial));
        const std::string plan = plan_id;
        Json stored = args;
        stored.set("dry_run", false);
        // Zero-padded ids sort by age, so the oldest un-applied plan is dropped first.
        while (b.plans.size() >= kKeptPlans) b.plans.erase(b.plans.begin());
        b.plans[plan] = {stored.dump(), b.ver()};
        out.set("ok", true);
        out.set("dry_run", true);
        out.set("plan", plan);
        Json predicted = predicted_json(totals);
        // Handles of objects a dry run created are reallocated when the plan is applied.
        predicted.set("predicted", true);
        out.set("predicted", std::move(predicted));
        out.set("ver", ver_json(b, b.ver()));
        if (mode == "full") out.set("ops", std::move(s.per_op));
        return reply(out);
    }

    const bool stepped = !scope.empty() || scope.side_edited();
    const bool changed = stepped || scope.map_replaced();
    scope.commit();
    commit_keys(*s.ctx);
    // A replayed run's pending deltas also hold the reverted pass, which the staged change list was never checked
    // against; such a rare run pays for the full publish.
    if (stepped && s.sliced && !s.replayed) b.end_batch_staged(*s.before, s.ctx->current(), s.ctx->changes_since_before.take({}), s.first_new_resource);
    else b.end_batch(changed);
    s.open = false;
    out.set("ok", true);
    out.set("step", stepped ? Json("Agent: " + label) : Json());
    out.set("applied", static_cast<u64>(s.applied));
    if (s.residual_m) out.set("max_residual_m", metres(*s.residual_m));
    out.set("ver", ver_json(b, b.ver()));
    if (mode != "none") {
        Json counts = predicted_json(totals);
        out.set("added", counts["added"]);
        out.set("changed", counts["changed"]);
        out.set("removed", counts["removed"]);
        out.set("counts", counts["counts"]);
    }
    if (mode == "full" || !s.atomic) out.set("ops", std::move(s.per_op));
    if (!scope.issues().empty()) {
        Json issues = Json::array();
        for (const ui::Issue& i : scope.issues()) issues.push(ui::finding_line(i));
        out.set("issues", std::move(issues));
    }

    const std::string validate = args["validate"].is_string() ? args["validate"].as_string() : "auto";
    if (validate != "none") {
        const std::vector<const model::ValidationIssue*> fresh = new_issues(c, s.issues_before);
        Json v = Json::object();
        std::size_t errors = 0, warnings = 0;
        for (const model::ValidationIssue* i : fresh) (i->severity == Severity::Blocking ? errors : warnings) += 1;
        v.set("new_errors", static_cast<u64>(errors));
        v.set("new_warnings", static_cast<u64>(warnings));
        Json top = Json::array();
        const std::size_t cap = validate == "full" ? fresh.size() : kTopIssues;
        for (std::size_t i = 0; i < fresh.size() && i < cap; ++i) {
            const std::string& m = fresh[i]->message;
            top.push(ui::finding_line({fresh[i]->severity, fresh[i]->code,
                                       validate == "full" || m.size() <= kIssueChars ? m : m.substr(0, kIssueChars) + "..."}));
        }
        v.set("top", std::move(top));
        v.set("export", export_problems(c, validate == "full"));
        out.set("validate", std::move(v));
    }

    if (const Json& then = args["then"]; then.is_array() && then.size() > 0) {
        const std::shared_ptr<const SceneSnapshot> after = b.snapshot();
        const mcp::CallContext                     call;
        Json results = Json::array();
        for (const Json& entry : then.items()) results.push(read_entry(b, call, *after, entry, true));
        out.set("then", std::move(results));
    }
    b.log("Agent: " + label + " - " + std::to_string(totals.added.size()) + " added, " + std::to_string(totals.changed.size()) +
              " changed, " + std::to_string(totals.removed.size()) + " removed",
          true);
    return reply(out);
}

mcp::ToolResult run_edit(Bridge& b, std::string_view args_json) {
    EditRun run(b);
    if (std::optional<mcp::ToolResult> answered = run.start(args_json)) return std::move(*answered);
    // Not done: an op waits for its worker.
    while (!run.step(std::numeric_limits<double>::infinity())) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return run.finish();
}

}  // namespace echo::agent

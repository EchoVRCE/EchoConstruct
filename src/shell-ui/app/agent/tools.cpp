// ec_read (the envelope and the read-kind registry), ec_history, ec_job's install approval, and ec_status's editor
// part. Reads run on the dispatch worker against the published snapshot unless their kind needs the main thread.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>
#include <optional>
#include <thread>

#include "collision_index.hpp"
#include "content.hpp"
#include "symmetry_measure.hpp"
#include "script_graphs.hpp"
#include "op_registry.hpp"
#include "read_kinds.hpp"
#include "drawn_geometry.hpp"
#include "space_bulk.hpp"
#include "spatial.hpp"
#include "tools.hpp"

#include <echo/foundation/work_counters.hpp>
#include <ui/game_names.hpp>
#include <ui/id_name_snapshot.hpp>
#include <ui/names.hpp>
#include <ui/number_flush_hold.hpp>

namespace echo::agent {
namespace {

using namespace std::chrono_literals;

constexpr auto        kMainReadTimeout = 30s;

Json ver_json(const Bridge& b, DocVer v) {
    Json j = Json::object();
    j.set("gen", v.gen);
    j.set("ver", v.ver);
    if (std::string map = b.map_of(v.gen); !map.empty()) j.set("map", std::move(map));
    return j;
}

Json entry_error(const std::string& kind, std::string code, std::string message) {
    Json e = Json::object();
    e.set("code", std::move(code));
    e.set("message", std::move(message));
    Json row = Json::object();
    row.set("k", kind);
    row.set("ok", false);
    row.set("error", std::move(e));
    return row;
}

Json vec_json(const Vec3& v) {
    Json j = Json::array();
    j.push(static_cast<double>(v.x));
    j.push(static_cast<double>(v.y));
    j.push(static_cast<double>(v.z));
    return j;
}

Json history_json(ui::EditorController& c, std::size_t limit) {
    const std::vector<ui::EditorController::HistoryStep> steps = c.history_steps();
    Json list = Json::array();
    const std::size_t first = steps.size() > limit ? steps.size() - limit : 0;
    for (std::size_t i = first; i < steps.size(); ++i) {
        Json s = Json::object();
        s.set("i", static_cast<u64>(i));
        s.set("label", steps[i].label);
        s.set("done", steps[i].done);
        if (steps[i].agent) s.set("agent", true);
        list.push(std::move(s));
    }
    Json out = Json::object();
    out.set("steps", std::move(list));
    out.set("total", static_cast<u64>(steps.size()));
    return out;
}

std::size_t done_count(ui::EditorController& c) {
    std::size_t done = 0;
    for (const ui::EditorController::HistoryStep& s : c.history_steps()) done += s.done;
    return done;
}

Result<std::string> read_history(const ReadContext& rc, const Json& args) {
    return history_json(*rc.shell, static_cast<std::size_t>(args["limit"].as_number(20))).dump();
}

const bool registered = [] {
    ReadKindDef scene;
    scene.kind      = "scene";
    scene.signature = "scene {op:summary|find|get|diff_since, level?, where?, fields?, cursor?, count_only?, group_by?}";
    scene.summary   = "The level at three levels of detail, rows matching a where, rows by handle, or changes since a ver.";
    scene.run       = [](const ReadContext& rc, const Json& args) { return read_scene(rc.snap, args); };
    register_read_kind(std::move(scene));

    ReadKindDef space;
    space.kind      = "space";
    space.signature = "space {queries:[{q:raycast|find_surface|overlap|nearest|check_placement|free_space|line_of_sight|"
                      "measure|ascii_map|regions|place|align|distribute|mirror|grid|visible|holes|overlaps, against?, ...}]}";
    space.summary   = "Spatial questions answered from the scene index; against:\"visual\" tests drawn triangles.";
    // Rays test collision unless told otherwise; overlap and nearest only when asked. Both indexes live on the main thread.
    space.main_thread_if = [](const Json& args) {
        const Json& queries = args["queries"];
        for (std::size_t i = 0; queries.is_array() && i < queries.size(); ++i) {
            const Json&        q = queries[i];
            const std::string& kind = q["q"].is_string() ? q["q"].as_string() : std::string();
            if (is_bulk_query(kind)) return true;   // drawn triangles by default
            const bool         ray = kind == "raycast" || kind == "find_surface" || kind == "line_of_sight";
            const std::string  against = q["against"].is_string() ? q["against"].as_string() : std::string(ray ? "collision" : "");
            if (against == "visual" || (against == "collision" && (ray || kind == "overlap" || kind == "nearest"))) return true;
            if (kind == "mirror" && q["mode"].is_string() && q["mode"].as_string() == "mirror") return true;   // measures models
        }
        return false;
    };
    space.run = [](const ReadContext& rc, const Json& args) {
        VisualRaycast   visual;
        SymmetryLookup  symmetry;
        CollisionLookup collision;
        std::map<std::string, SymmetryRecord, std::less<>> measured;
        std::optional<DrawnGeometry> drawn;
        if (rc.shell && rc.live) {
            drawn.emplace(*rc.live, rc.snap);
            visual = [&drawn](Vec3 origin, Vec3 dir, f32 max) { return drawn->raycast(origin, dir, max); };
            symmetry = measuring_lookup(*rc.live, rc.snap, measured);
        }
        if (rc.shell) collision = current_collision_index(*rc.shell);
        return read_space(rc.snap, args, visual, symmetry, collision.index.get(), collision.building, drawn ? &*drawn : nullptr);
    };
    register_read_kind(std::move(space));

    ReadKindDef history;
    history.kind        = "history";
    history.signature   = "history {limit?}";
    history.summary     = "The undo history, oldest first, with each step's label and whether it is done.";
    history.main_thread = true;
    history.run         = read_history;
    register_read_kind(std::move(history));
    return true;
}();

std::optional<InstallKind> install_kind(const std::string& kind) {
    if (kind == "play") return InstallKind::Play;
    if (kind == "play_stage_only") return InstallKind::PlayStageOnly;
    if (kind == "export_into_game") return InstallKind::ExportIntoGame;
    if (kind == "open_project") return InstallKind::OpenProject;
    if (kind == "new_project") return InstallKind::NewProject;
    if (kind == "save_template") return InstallKind::SaveTemplate;
    return std::nullopt;
}

// ec_job start open_project / new_project / save_template: the request is checked on the main thread and waits for the user's
// Approve on the agent card, as Play does. One awaiting request per session (MCP 13.1): a busy session gets E_BUSY
// naming what the user has not answered yet, never that request's ticket.
mcp::ToolResult start_project_request(Bridge& b, const mcp::CallContext& ctx, InstallKind kind, const Json& args) {
    MainResult<InstallRequest> checked = b.on_main<InstallRequest>(
        [kind, args](ui::EditorController& c) { return project_request(c, kind, args); }, 1.0);
    if (checked.wait_for(30s) != std::future_status::ready) return mcp::retryable_error("E_BUSY", "The editor did not answer within 30 s");
    Result<InstallRequest> asked = checked.get();
    if (!asked.ok()) {
        const Diagnostic& why = asked.diagnostics().front();
        return why.code == "E_BUSY" ? mcp::retryable_error(why.code, why.message) : mcp::tool_error(why.code, why.message);
    }
    InstallRequest request = std::move(asked.value());
    request.session = ctx.session;
    request.client  = ctx.client;
    const InstallRequest          kept   = request;
    const ApprovalQueue::Enqueued queued = b.approvals().enqueue(std::move(request));
    Json out = Json::object();
    if (!queued.fresh && !g_mutant_ops6_reuse_ticket) {
        const std::optional<InstallRequest> waiting = b.approvals().request(queued.ticket);
        const char* title = install_kind_title(waiting ? waiting->kind : InstallKind::Play);
        return mcp::retryable_error("E_BUSY", std::string("The user has not answered the assistant's earlier request to ") + title + " yet.");
    }
    if (queued.fresh) remember_install(queued.ticket, kept);
    if (queued.fresh && g_mutant_ops6_no_approval) {
        MainResult<bool> now = b.on_main<bool>([&b, ticket = queued.ticket](ui::EditorController&) -> Result<bool> {
            on_install_decided(b, ticket, ApprovalState::Approved);
            return true;
        }, 1.0);
        now.wait_for(30s);
    }
    out.set("ok", true);
    out.set("job", "approval:" + std::to_string(queued.ticket));
    out.set("state", approval_state_name(ApprovalState::Awaiting));
    out.set("map", kept.map);
    if (!kept.notice.empty()) out.set("notice", kept.notice);
    out.set("expires_in_s", static_cast<u64>(std::chrono::duration_cast<std::chrono::seconds>(ApprovalQueue::kExpiry).count()));
    out.set("message", std::string("Waiting for the user to click Approve in the editor; nothing changes until then. Poll {\"op\":\"status\",\"job\":\"approval:") +
                           std::to_string(queued.ticket) + "\"}.");
    return {false, out.dump(), {}};
}

std::optional<u32> approval_ticket(const Json& job) {
    const std::string& s = job.as_string();
    if (!s.starts_with("approval:")) return std::nullopt;
    try {
        return static_cast<u32>(std::stoul(s.substr(9)));
    } catch (...) {
        return std::nullopt;
    }
}

mcp::ToolResult reply(const Json& out) { return {false, out.dump(), {}}; }

bool holds_unnamed_handle(const Json& j) {
    if (j.is_string()) return j.as_string().starts_with("unnamed ");
    for (const Json& item : j.items())
        if (holds_unnamed_handle(item)) return true;
    return false;
}

// AI parity (FWR-79): a read takes the "unnamed <kind> #n" name it was shown wherever it takes an id, as ops do.
Json with_handles(const Json& j, const ui::NameTable& names, const model::Document& doc) {
    if (j.is_string()) {
        const std::optional<u64> id = ui::resolve_unnamed(j.as_string());
        return id ? id_json(HexKey(*id, foundation::k0xHex16)) : j;
    }
    if (!j.is_array() && !j.is_object()) return j;
    Json out = j.is_array() ? Json::array() : Json::object();
    for (std::size_t i = 0; i < j.size(); ++i) {
        Json value = with_handles(j.items()[i], names, doc);
        if (j.is_array()) out.push(std::move(value));
        else out.set(j.keys()[i], std::move(value));
    }
    return out;
}

// The document is main-thread only, so a read that names an unnamed object resolves it there first.
Result<Json> resolved_reads(Bridge& b, const Json& reads) {
    if (!holds_unnamed_handle(reads)) return reads;
    MainResult<std::string> pending = b.on_main<std::string>(
        [reads](ui::EditorController& c) { return Result<std::string>(with_handles(reads, c.session().names(), c.document()).dump()); }, 0.5);
    if (pending.wait_for(kMainReadTimeout) != std::future_status::ready) {
        return Result<Json>(std::vector<Diagnostic>{agent_error("E_BUSY", "The editor did not answer within 30 s", "Retry the read.")});
    }
    Result<std::string> shown = pending.get();
    if (!shown.ok()) return Result<Json>(std::vector<Diagnostic>(shown.diagnostics().begin(), shown.diagnostics().end()));
    std::optional<Json> parsed = Json::parse(shown.value());
    if (!parsed) return Result<Json>(std::vector<Diagnostic>{agent_error("E_INTERNAL", "the resolved read arguments are not JSON", "Retry the read.")});
    return std::move(*parsed);
}

}  // namespace

Json read_entry(Bridge& b, const mcp::CallContext& call, const SceneSnapshot& snap, const Json& entry, bool on_main_thread) {
    const std::string& kind = entry["k"].as_string();
    const ReadKindDef* def  = find_read_kind(kind);
    if (def == nullptr) {
        std::string known;
        for (const ReadKindDef& d : read_kinds()) known += (known.empty() ? "" : ", ") + d.kind;
        return entry_error(kind, "E_NOT_IMPLEMENTED", "ec_read kind \"" + kind + "\" is not available yet; the kinds are " + known);
    }
    // On the worker the prefetch waits for what the main thread is still building, so the read item never does.
    // Inside an edit batch the main thread is already held: the read builds its collision listing in place.
    std::shared_ptr<const CollisionPieces> collision;
    if (def->prefetch != nullptr && !on_main_thread) {
        Result<std::shared_ptr<const CollisionPieces>> fetched = def->prefetch(b, entry);
        if (!fetched.ok()) {
            const Diagnostic& d = fetched.diagnostics().front();
            return entry_error(kind, d.code, d.message);
        }
        collision = std::move(fetched.value());
    }
    Result<std::string> r;
    const bool needs_main = def->main_thread || (def->main_thread_if && def->main_thread_if(entry));
    if (needs_main && !on_main_thread) {
        const std::shared_ptr<const SceneSnapshot> held = b.snapshot();
        MainResult<std::string> pending = b.on_main<std::string>(
            [def, entry, held, call, collision, &b](ui::EditorController& c) {
                return def->run(ReadContext{&c, *held, call, b.live_scene(), collision}, entry);
            },
            def->cost_ms);
        if (pending.wait_for(kMainReadTimeout) != std::future_status::ready) {
            return entry_error(kind, "E_BUSY", "The editor did not answer within 30 s");
        }
        r = pending.get();
    } else if (collision != nullptr) {
        const std::shared_ptr<const SceneSnapshot> held = b.snapshot();   // as fresh as the main path's
        r = def->run(ReadContext{nullptr, *held, call, nullptr, collision}, entry);
    } else {
        r = def->run(ReadContext{on_main_thread ? &b.controller() : nullptr, snap, call, on_main_thread ? b.live_scene() : nullptr}, entry);
    }
    if (!r.ok()) {
        const Diagnostic& d = r.diagnostics().empty() ? Diagnostic{Severity::Blocking, "E_FAILED", "The read failed", {}} : r.diagnostics().front();
        return entry_error(kind, d.code, d.message);
    }
    Json row = Json::object();
    row.set("k", kind);
    row.set("ok", true);
    std::optional<Json> value = Json::parse(r.value());
    row.set("value", value ? std::move(*value) : Json(r.value()));
    return row;
}

mcp::ToolResult run_read(Bridge& b, const mcp::CallContext& ctx, std::string_view args_json) {
    const std::optional<Json> args = Json::parse(args_json);
    if (!args) return mcp::tool_error("E_ARGS", "ec_read arguments are not JSON");
    const std::shared_ptr<const SceneSnapshot> snap = b.snapshot();
    // Opt-in guard: the user opened another map since the agent last read (ver.gen jumps on every new document).
    if ((*args)["if_gen"].is_number() && static_cast<u64>((*args)["if_gen"].as_number()) != snap->ver.gen) {
        return mcp::tool_error("E_MAP_CHANGED", "the open map changed: gen " + std::to_string(snap->ver.gen) + ", the call expected " +
                                                    (*args)["if_gen"].dump(),
                               "The user opened another level or project; read scene summary again before acting on old ids.");
    }
    const Result<Json> reads = resolved_reads(b, (*args)["reads"]);
    if (!reads.ok()) return mcp::retryable_error(reads.diagnostics().front().code, reads.diagnostics().front().message);
    Json results = Json::array();
    for (const Json& entry : reads.value().items()) {
        if (ctx.cancelled && ctx.cancelled->load()) return mcp::retryable_error("E_CANCELLED", "Cancelled");
        results.push(read_entry(b, ctx, *snap, entry, false));
    }
    Json out = Json::object();
    out.set("ver", ver_json(b, snap->ver));
    out.set("results", std::move(results));
    return b.note_map_change(ctx, reply(out));
}

mcp::ToolResult run_history(Bridge& b, std::string_view args_json) {
    const std::optional<Json> parsed = Json::parse(args_json);
    if (!parsed) return mcp::tool_error("E_ARGS", "ec_history arguments are not JSON");
    const Json& args = *parsed;
    ui::EditorController& c = b.controller();
    if (!c.session().is_open()) return mcp::tool_error("E_NO_LEVEL", "No level is open");
    const std::string& op = args["op"].as_string();
    if (op == "list") return reply(history_json(c, static_cast<std::size_t>(args["limit"].as_number(20))));
    if (c.previewing()) return mcp::retryable_error("E_BUSY", "The user is dragging an object; nothing was undone", "Retry after 500 ms.");

    Json out = Json::object();
    if (op == "undo" || op == "redo") {
        const std::size_t n = static_cast<std::size_t>(args["n"].as_number(1));
        std::size_t       moved = 0;
        while (moved < n && (op == "undo" ? c.undo() : c.redo())) ++moved;
        if (moved > 0) b.publish_now();
        out.set(op == "undo" ? "undone" : "redone", static_cast<u64>(moved));
    } else if (op == "checkpoint") {
        const std::string& name = args["name"].as_string();
        if (name.empty()) return mcp::tool_error("E_ARGS", "checkpoint needs a name");
        b.checkpoints[name] = done_count(c);
        out.set("checkpoint", name);
    } else if (op == "revert_to") {
        const auto it = b.checkpoints.find(args["name"].as_string());
        if (it == b.checkpoints.end()) return mcp::tool_error("E_ARGS", "No checkpoint has that name", "ec_history checkpoint first.");
        if (!c.jump_history(it->second)) return mcp::tool_error("E_HISTORY", "A step refused to undo or redo; the history stopped part way");
        b.publish_now();
        out.set("reverted_to", it->first);
    } else {
        return mcp::tool_error("E_ARGS", "op is list, undo, redo, checkpoint or revert_to");
    }
    out.set("ok", true);
    out.set("undo", c.undo_label());
    out.set("redo", c.redo_label());
    out.set("ver", ver_json(b, b.ver()));
    return reply(out);
}

mcp::ToolResult run_job(Bridge& b, const mcp::CallContext& ctx, std::string_view args_json) {
    const std::optional<Json> parsed = Json::parse(args_json);
    if (!parsed) return mcp::tool_error("E_ARGS", "ec_job arguments are not JSON");
    const Json&        args = *parsed;
    const std::string& op   = args["op"].as_string();
    Json out = Json::object();
    if (op == "start") {
        const std::optional<InstallKind> kind = install_kind(args["kind"].as_string());
        if (!kind) return run_content_job(b, ctx, args);
        if (is_project_request(*kind)) return start_project_request(b, ctx, *kind, args);
        InstallRequest request;
        request.session     = ctx.session;
        request.client      = ctx.client;
        request.map         = args["map"].as_string();
        request.destination = args["destination"].as_string();
        request.kind        = *kind;
        request.at_request  = b.ver();
        if (*kind != InstallKind::ExportIntoGame) {
            Result<ui::PlayStart> start = parse_play_start(args["start"]);
            if (!start.ok()) return mcp::tool_error(start.diagnostics().front().code, start.diagnostics().front().message);
            if (!g_mutant_ops6_play_start_dropped) request.start = start.value();
        }
        const std::string             map    = request.map;
        const InstallRequest          kept   = request;
        const ApprovalQueue::Enqueued queued = b.approvals().enqueue(std::move(request));
        const u32                     ticket = queued.ticket;
        if (queued.fresh) remember_install(ticket, kept);
        if (!queued.fresh) {
            return mcp::tool_error("E_JOB_RUNNING", "This session already has an install waiting for the user: approval:" + std::to_string(ticket),
                                   "Poll it with {\"op\":\"status\",\"job\":\"approval:" + std::to_string(ticket) + "\"} or cancel it first.");
        }
        // The request is queued without the main thread (the user may be mid-drag). The main thread then lists the
        // unchecked script parts onto the ticket: the prompt holds Approve until they are listed (S3 ruling 2, N2),
        // and the reply carries them when the editor answers within a frame or so, else `status` does.
        MainResult<std::string> scan = b.on_main<std::string>(
            [&b, ticket, map](ui::EditorController& c) -> Result<std::string> {
                const std::vector<UncheckedPart> parts = unchecked_for(c, map.empty() ? script_map_name(c) : map);
                const std::string warnings = unchecked_warnings(parts).dump();
                b.approvals().set_unchecked(ticket, unchecked_lines(parts), warnings);
                return warnings;
            },
            1.0);
        std::optional<Json> warnings;
        if (scan.wait_for(250ms) == std::future_status::ready) {
            const Result<std::string> scanned = scan.get();
            if (scanned.ok()) warnings = Json::parse(scanned.value());
        }
        if (g_mutant_job_waits) {
            const auto give_up = std::chrono::steady_clock::now() + 3s;
            while (b.approvals().state(ticket) == ApprovalState::Awaiting && std::chrono::steady_clock::now() < give_up) std::this_thread::sleep_for(10ms);
        }
        out.set("ok", true);
        out.set("job", "approval:" + std::to_string(ticket));
        out.set("state", approval_state_name(ApprovalState::Awaiting));
        if (warnings) out.set("warnings", std::move(*warnings));
        else out.set("warnings_pending", true);
        out.set("expires_in_s", static_cast<u64>(std::chrono::duration_cast<std::chrono::seconds>(ApprovalQueue::kExpiry).count()));
        out.set("message", std::string("Waiting for the user to click Approve in the editor; nothing is installed until then. ") +
                               (warnings ? "" : "The unchecked script parts are still being listed; status carries them. ") +
                               "Poll {\"op\":\"status\",\"job\":\"approval:" + std::to_string(ticket) + "\"}.");
        return reply(out);
    }
    const std::optional<u32> ticket = approval_ticket(args["job"]);
    if (!ticket) return run_content_job(b, ctx, args);
    if (op != "status" && op != "cancel") {
        return mcp::tool_error("E_NOT_IMPLEMENTED", "ec_job " + op + " is not implemented yet for this job");
    }
    if (op == "cancel") b.approvals().withdraw(*ticket, ctx.session);
    const std::optional<ApprovalState> state = b.approvals().state_for(*ticket, ctx.session);
    if (!state) return mcp::tool_error("E_JOB_UNKNOWN", "No job " + args["job"].as_string() + " belongs to this session");
    out.set("ok", true);
    out.set("job", args["job"]);
    out.set("state", approval_state_name(*state));
    if (const std::optional<InstallRequest> asked = b.approvals().request(*ticket); asked && asked->unchecked_known) {
        out.set("warnings", Json::parse(asked->unchecked_warnings).value_or(Json::array()));
    }
    if (const std::optional<std::string> job = job_of_ticket(*ticket)) out.set("started", *job);
    return reply(out);
}

std::string editor_status(Bridge& b) {
    ui::EditorController& c = b.controller();
    Json j = Json::object();
    j.set("level_open", c.session().is_open());
    if (c.session().is_open()) {
        // level: the stock level the map is made from; map: the name it exports and plays under; project: the saved
        // project's file name, empty until it is saved.
        const std::u8string project = c.session().project_path().stem().u8string();
        j.set("level", c.session().settings().level_name);
        j.set("map", c.session().export_map_name());
        j.set("project", std::string(project.begin(), project.end()));
    }
    j.set("ver", ver_json(b, b.ver()));
    j.set("objects", static_cast<u64>(b.snapshot()->rows().size()));
    j.set("selected", static_cast<u64>(c.selection().size()));
    j.set("undo", c.undo_label());
    j.set("redo", c.redo_label());
    j.set("busy", c.previewing());
    j.set("approvals_awaiting", static_cast<u64>(b.approvals().awaiting().size()));
    if (const std::optional<Bridge::EditProgress> p = b.edit_progress()) {
        Json applying = Json::object();
        applying.set("label", p->label);
        applying.set("done", static_cast<u64>(p->done));
        applying.set("total", static_cast<u64>(p->total));
        j.set("applying", std::move(applying));
    }
    Json heavy = Json::array();
    for (const HeavyOp& h : b.costs().heavy()) {
        Json row = Json::object();
        row.set("op", h.key);
        row.set("ms", std::round(h.ms * 10.0) / 10.0);
        heavy.push(std::move(row));
    }
    j.set("heavy_ops", std::move(heavy));
    return j.dump();
}

// AI parity (FWR-81, FWR-93 d, FWR-101): a result or text with no id token needs no names and goes out as it was made,
// on any thread; one with a token, JSON or text alike, is named against the open document on the main thread, the
// only thread that may name (FWR-85). A worker never names: if the main thread does not answer, the agent gets the
// busy error instead.
// Rule W (FW-HEXFIX 2.1): a read runs on the MCP pool, so it names ids through the document and game names the main
// thread hands over when the call starts. A main thread too busy to answer refuses the read with a retryable E_BUSY.
// The read's two name sources, taken on the main thread; none while the main thread is too busy to answer. A read
// called on the main thread names there, since it would wait on itself; one during a batch, which holds the main
// thread, takes the names of the state before the batch, the state it reads.
std::optional<foundation::IdNamerSources> read_names(Bridge& b) {
    if (b.on_main_thread()) return b.read_names_now();
    if (std::optional<foundation::IdNamerSources> held = b.batch_read_names()) return held;
    MainResult<foundation::IdNamerSources> pending = b.on_main<foundation::IdNamerSources>(
        [&b](ui::EditorController&) { return Result<foundation::IdNamerSources>(b.read_names_now()); }, 0.5,
        mcp::MainCost::FindOwned);
    if (pending.wait_for(kMainReadTimeout) == std::future_status::ready) {
        if (Result<foundation::IdNamerSources> names = pending.get(); names.ok()) return std::move(names.value());
    }
    return std::nullopt;
}

namespace {

// Rises when a name a reply could show may have changed (OWNERFIX6 F3). A drag moves none of it, a rename moves the
// labels, a document replace the generation, a published name-affecting edit the name revision, a table load the epoch.
struct NameGuard {
    u64 generation{}, labels{}, names{}, tables{};
    friend bool operator==(const NameGuard&, const NameGuard&) = default;
};

NameGuard name_guard(const ui::EditorController& c) {
    if (perf::mutant("of6-guard-edit-revision")) return NameGuard{c.document_generation(), c.edit_revision(), 0, 0};
    return NameGuard{c.document_generation(), perf::mutant("of6-guard-no-labels") ? 0 : c.label_revision(), c.name_revision(),
                     ui::name_table_epoch()};
}

// One reply's naming: the wire it reads and the pass over it, shared with the main items, which may outlive a worker
// that gave up waiting. Only main items touch it until the worker has their answer. The per-turn number flush waits
// while it lives, so an id that is pending in slice 1 is still pending, and reads the same, in the last slice.
struct SlicedNaming {
    explicit SlicedNaming(AgentWire w) : wire(std::move(w)), pass(wire) {}
    ui::NumberFlushHold      hold;
    AgentWire                wire;
    NamingPass               pass;
    std::optional<NameGuard> guard;   // as the first slice, or the last restart, read it
    NamingStats              stats;
};

constexpr auto kNamingSlice = 3ms;

// Slices are cut by time alone: name_some reads the clock after every request, and a count cap only adds frames.
std::size_t naming_slice_count() {
    return perf::mutant("of6-naming-count-cap") ? 256 : std::numeric_limits<std::size_t>::max();
}

// Names `r` in main-thread items of at most 3 ms each, in plan order. A name source that moves between
// two slices restarts the pass from request 0, so a reply never mixes names from before and after a rename.
mcp::ToolResult named_in_slices(Bridge& b, mcp::ToolResult r, AgentWire wire) {
    auto       naming   = std::make_shared<SlicedNaming>(std::move(wire));
    const auto deadline = std::chrono::steady_clock::now() + kMainReadTimeout;
    naming->stats.requests = naming->pass.requests();
    while (!naming->pass.done()) {
        MainResult<bool> pending = b.on_main<bool>(
            [naming](ui::EditorController& c) {
                const auto      start = std::chrono::steady_clock::now();
                const NameGuard now   = name_guard(c);
                if (!naming->guard) {
                    naming->guard = now;
                } else if (*naming->guard != now && !perf::mutant("of6-slices-no-guard")) {
                    naming->pass.restart();
                    naming->guard = now;
                    ++naming->stats.restarts;
                }
                if (perf::mutant("of6-name-fallback-one-item") && naming->stats.restarts >= 2)
                    naming->pass.name_some(c.session().names(), &c.document(), std::chrono::steady_clock::duration::max(), naming->pass.requests());
                else
                    naming->pass.name_some(c.session().names(), &c.document(), kNamingSlice, naming_slice_count());
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                ++naming->stats.slices;
                naming->stats.slices_ms += ms;
                naming->stats.max_slice_ms = std::max(naming->stats.max_slice_ms, ms);
                if (ms > 4.0) ++naming->stats.past_cut;   // I4a's naming fallback count
                return Result<bool>(naming->pass.done());
            },
            0.5, mcp::MainCost::FindOwned);
        if (pending.wait_until(deadline) != std::future_status::ready || !pending.get().ok()) return unanswered_reply(r.json);
    }
    naming->stats.conversions          = naming->pass.conversions();
    naming->stats.distinct_conversions = naming->pass.distinct_conversions();
    note_naming_stats(naming->stats);
    r.json = naming->pass.shown();
    return r;
}

}  // namespace

GatedResult gated(Bridge& b, mcp::ToolResult r, NameOn where) {
    AgentWire wire(r.json);
    if (!wire.wants_names()) return GatedResult(std::move(r));
    if (where == NameOn::Nowhere) {
        r.json = wire.shown(ui::NameTable{}, nullptr);
        return GatedResult(std::move(r));
    }
    if (where == NameOn::Here) {
        const ui::EditorController& c = b.controller();
        r.json = wire.shown(c.session().names(), &c.document());
        return GatedResult(std::move(r));
    }
    if (perf::mutant("of6-whole-name-on-main")) {   // today's single naming item
        MainResult<std::string> pending = b.on_main<std::string>(
            [wire](ui::EditorController& c) { return Result<std::string>(wire.shown(c.session().names(), &c.document())); },
            0.5, mcp::MainCost::FindOwned);
        if (pending.wait_for(kMainReadTimeout) == std::future_status::ready) {
            Result<std::string> shown = pending.get();
            if (shown.ok()) {
                r.json = std::move(shown.value());
                return GatedResult(std::move(r));
            }
        }
        return GatedResult(unanswered_reply(r.json));
    }
    return GatedResult(named_in_slices(b, std::move(r), std::move(wire)));
}

mcp::ToolResult unanswered_reply(std::string_view made) {
    if (perf::mutant("ux2c3-timeout-names")) return mcp::ToolResult{false, AgentWire(std::string(made)).shown(ui::NameTable{}, nullptr), {}};
    // Not retryable: an edit may have been applied before its result could be named.
    return mcp::tool_error("E_BUSY", "The editor did not answer within 30 s, so the result was not shown",
                           "The call may have finished: read the scene before you repeat it.");
}

std::string gated_text(Bridge& b, std::string_view text, NameOn where) {
    return gated(b, mcp::ToolResult{false, std::string(text), {}}, where).wire().json;
}

GatedResult gated_unnamed(mcp::ToolResult r) {
    const ui::NameTable no_names;
    r.json = AgentWire(std::move(r.json)).shown(no_names, nullptr);
    return GatedResult(std::move(r));
}

void install_docs_hook(mcp::EcToolHooks& hooks, GatedHook docs) { hooks.docs = std::move(docs); }

void install_agent_hooks(mcp::EcToolHooks& hooks, Bridge& b) {
    hooks.edit        = [&b](std::string_view args) { return gated(b, run_edit(b, args), NameOn::Here); };
    hooks.edit_worker = [&b](const mcp::CallContext& ctx, std::string_view args) {
        return gated(b, b.call_edit(ctx, std::string(args)), NameOn::Main);
    };
    hooks.history = [&b](std::string_view args) {
        // An undo now would take part of the open batch's step.
        if (b.edit_running())
            return gated(b, mcp::retryable_error("E_BUSY", "An ec_edit call is still applying; nothing was undone", "Retry after 500 ms."), NameOn::Here);
        return gated(b, run_history(b, args), NameOn::Here);
    };
    hooks.read = [&b](const mcp::CallContext& ctx, std::string_view args) {
        const std::optional<foundation::IdNamerSources> names = read_names(b);
        if (!names)
            return gated(b, mcp::retryable_error("E_BUSY", "The editor is busy, so nothing was read", "Retry after 500 ms."), NameOn::Here);
        const foundation::ScopedIdNamer namer(names->document, names->game);
        return gated(b, run_read(b, ctx, args), NameOn::Main);
    };
    hooks.job  = [&b](const mcp::CallContext& ctx, std::string_view args) { return gated(b, run_job(b, ctx, args), NameOn::Main); };
    // Shown without the document, so it never waits on the main thread.
    hooks.editor_status = [&b] { return gated_unnamed(mcp::ToolResult{false, editor_status(b), {}}); };
    clear_content_jobs();
    b.approvals().on_change = [&b](u32 ticket, ApprovalState state) { on_install_decided(b, ticket, state); };
}

}  // namespace echo::agent

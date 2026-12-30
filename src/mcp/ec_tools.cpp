#include <echo/mcp/ec_tools.hpp>
#include <echo/mcp/json.hpp>

#include <algorithm>

namespace echo::mcp {
namespace {

using namespace std::chrono_literals;

constexpr auto kEditorStatusTimeout = 2s;    // ec_status answers without the editor part rather than wait longer
constexpr auto kMainThreadTimeout   = 30s;   // MCP_DESIGN 5: a main-thread call not started by then is dropped
constexpr int  kDefaultRenderWaitMs = 10000;
constexpr int  kMaxRenderWaitMs     = 10000;

constexpr std::string_view kConventions =
    "Y-up, metres; right-handed; yaw 0 looks down +Z; Quat{x,y,z,w}; Euler degrees in YXZ order; transforms are world-space";

using Hooks = std::shared_ptr<const EcToolHooks>;

bool cancelled(const CallContext& ctx) {
    return ctx.cancelled && ctx.cancelled->load();
}

ToolResult not_implemented(std::string_view tool) {
    return tool_error("E_NOT_IMPLEMENTED", std::string(tool) + " is not implemented yet", "ec_status lists the tools that are ready.");
}

Json scope_list(u32 scopes) {
    Json list = Json::array();
    if (scopes & Read) list.push("read");
    if (scopes & Edit) list.push("edit");
    if (scopes & Jobs) list.push("jobs");
    if (scopes & Files) list.push("files");
    if (scopes & Play) list.push("play");
    return list;
}

// Runs a ToolResult-returning hook on the main thread for a dispatch worker.
ToolResult on_main(const Hooks& hooks, const CallContext& ctx, std::string_view tool,
                   const std::function<GatedResult(std::string_view)>& hook, std::string_view args) {
    if (!hook || !hooks->main) return not_implemented(tool);
    std::string args_copy(args);
    MainReply<ToolResult> reply = run_on_main<ToolResult>(*hooks->main, ctx, [hook, args_copy] { return hook(args_copy).wire(); }, kMainThreadTimeout);
    switch (reply.outcome) {
    case MainQueue::Outcome::Ran: return std::move(*reply.value);
    case MainQueue::Outcome::Cancelled: return retryable_error("E_CANCELLED", "Cancelled before the editor ran it");
    case MainQueue::Outcome::Full: return retryable_error("E_BUSY", "The editor's agent queue is full", "Retry after 250 ms.");
    case MainQueue::Outcome::Closed: return retryable_error("E_BUSY", "The agent server is shutting down");
    case MainQueue::Outcome::TimedOut: break;
    }
    return retryable_error("E_BUSY", "The editor did not start the call within 30 s; nothing was applied", "Retry after 1000 ms.");
}

ToolResult status(const Hooks& hooks, const CallContext& ctx, std::string_view args_json) {
    const Json args = Json::parse(args_json).value_or(Json::object());
    Json out = Json::object();
    Json server = Json::object();
    server.set("name", "echoconstruct");
    server.set("version", hooks->limits.version);
    server.set("protocol", "2025-11-25");
    out.set("server", std::move(server));
    Json session = Json::object();
    session.set("id", ctx.session);
    session.set("client", ctx.client);
    out.set("session", std::move(session));
    out.set("scopes", scope_list(ctx.scopes));

    Json editor;
    Json busy;
    if (hooks->editor_status && hooks->main) {
        auto reply = run_on_main<std::string>(*hooks->main, ctx, [status = hooks->editor_status] { return status().wire().json; }, kEditorStatusTimeout);
        if (reply.outcome == MainQueue::Outcome::Ran) {
            if (std::optional<Json> parsed = Json::parse(*reply.value)) editor = std::move(*parsed);
        } else if (reply.outcome == MainQueue::Outcome::Cancelled) {
            return retryable_error("E_CANCELLED", "Cancelled");
        } else {
            busy = "the editor's main thread did not answer within 2 s (a modal dialog or a long operation)";
        }
    }
    out.set("editor", std::move(editor));
    out.set("busy", std::move(busy));
    out.set("conventions", kConventions);
    if (!hooks->docs_hash.empty()) {
        Json docs = Json::object();
        docs.set("hash", hooks->docs_hash);
        docs.set("index", "ec_docs {} lists the topics; read start_here first");
        out.set("docs", std::move(docs));
        if (const Json& skill = args["skill_hash"]; skill.is_string()) out.set("skill_stale", skill.as_string() != hooks->docs_hash);
    }

    Json limits = Json::object();
    limits.set("max_sessions", hooks->limits.max_sessions);
    limits.set("calls_in_flight", hooks->limits.max_calls_in_flight);
    limits.set("calls_per_second", hooks->limits.calls_per_second);
    limits.set("request_bytes", 1u << 20);
    out.set("limits", std::move(limits));

    Json tools = Json::object();
    Json cols = Json::array();
    cols.push("tool");
    cols.push("state");
    tools.set("cols", std::move(cols));
    Json rows = Json::array();
    const std::pair<const char*, bool> ready[] = {
        {"ec_status", true}, {"ec_docs", bool(hooks->docs)}, {"ec_read", bool(hooks->read)}, {"ec_edit", bool(hooks->edit)},
        {"ec_render", hooks->capture != nullptr}, {"ec_job", bool(hooks->job)}, {"ec_history", bool(hooks->history)}};
    for (const auto& [name, ok] : ready) {
        Json row = Json::array();
        row.push(name);
        row.push(ok ? "ready" : "not implemented yet");
        rows.push(std::move(row));
    }
    tools.set("rows", std::move(rows));
    out.set("tools", std::move(tools));

    // include: the level summary (scene summary) and issue rows (validate), read through ec_read's own path.
    Json unavailable = Json::array();
    const Json& include = args["include"];
    for (const Json& wanted : include.is_array() ? include.items() : std::vector<Json>{}) {
        const std::string& what = wanted.as_string();
        const char* read_args = what == "summary" ? R"({"reads":[{"k":"scene","op":"summary"}]})"
                                : what == "issues" ? R"({"reads":[{"k":"validate"}]})"
                                                   : nullptr;
        std::optional<Json> answer;
        if (read_args != nullptr && hooks->read) {
            const ToolResult r = hooks->read(ctx, read_args).wire();
            if (!r.is_error) answer = Json::parse(r.json);
        }
        const Json* first = answer ? &(*answer)["results"][std::size_t{0}] : nullptr;
        if (first != nullptr && first->find("value") && !first->find("error")) {
            out.set(what, (*first)["value"]);
        } else {
            unavailable.push(what);
        }
    }
    if (unavailable.size()) out.set("include_unavailable", std::move(unavailable));
    return {false, out.dump(), {}};
}

ToolResult render(const Hooks& hooks, const CallContext& ctx, std::string_view args_json) {
    if (!hooks->capture) return not_implemented("ec_render");
    const Json args    = Json::parse(args_json).value_or(Json::object());
    const int  wait_ms = std::clamp(static_cast<int>(args["wait_ms"].as_number(kDefaultRenderWaitMs)), 0, kMaxRenderWaitMs);
    std::future<ToolResult> frame = hooks->capture->submit(args_json, ctx);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
    for (;;) {
        if (frame.wait_for(10ms) == std::future_status::ready) return frame.get();
        if (cancelled(ctx)) return retryable_error("E_CANCELLED", "Render cancelled");
        if (std::chrono::steady_clock::now() >= deadline)
            return retryable_error("E_BUSY", "The render did not finish within wait_ms", "Retry with a larger wait_ms (max 10000).");
    }
}

ToolResult job(const Hooks& hooks, const CallContext& ctx, std::string_view args_json) {
    const Json         args = Json::parse(args_json).value_or(Json::object());
    const std::string& kind = args["kind"].as_string();
    const bool install = kind == "play" || kind == "play_stage_only" || kind == "export_into_game";
    if (install && !(ctx.scopes & Play)) {
        return tool_error("E_PERMISSION", "Play and Export into the game need the jobs scope plus the Play opt-in, and the user approves each one",
                          "Ask the user to turn on Settings > Agents > Let agents request Play.");
    }
    return hooks->job ? hooks->job(ctx, args_json).wire() : not_implemented("ec_job");
}

constexpr std::string_view kString = R"({"type":"string"})";
constexpr std::string_view kVec3   = R"({"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3})";

constexpr ToolParam kRenderParams[] = {
    {"view", R"({"enum":["top_down","elevation","camera","focus","user"]})"},
    {"collect", R"({"type":["string","array"],"items":{"type":"string"},"maxItems":8})"},
    {"views", R"({"type":"array","items":{"type":"object"},"minItems":1,"maxItems":4})"},
    {"region", kString},
    {"px", R"({"type":"integer","minimum":64,"maximum":2048})"},
    {"wait_ms", R"({"type":"integer","minimum":0,"maximum":10000})"},
    {"inline", R"({"type":"boolean"})"},
    {"axis", kString},
    {"eye", kVec3},
    {"look_at", kVec3},
    {"fov", R"({"type":"number"})"},
    {"ids", R"({"type":"array","items":{"type":"string"}})"},
    {"label", kString},
    {"highlight", R"({"type":"array","items":{"type":"string"}})"},
    {"after", kString},
    {"material", kString},
    {"ball", R"({"enum":["moving","still","both"]})"},
    {"target", kString},
};

constexpr ToolParam kJobParams[] = {
    {"op", R"({"enum":["start","wait","status","list","log","cancel","result","play_without_bake"]})"},
    {"kind", kString},
    {"state", R"({"enum":["running","done","failed","cancelled"]})"},
    {"wait", R"({"type":"boolean"})"},
    {"timeout_s", R"({"type":"integer","minimum":1,"maximum":600})"},
    {"job", kString},
    {"filter", kString},
    {"since", R"({"type":"integer"})"},
    {"request_id", R"({"type":"string","maxLength":128})"},
    {"material", kString},
    {"input", kString},
    {"file", kString},
    {"mode", kString},
    {"srgb", R"({"type":"array","items":{"type":"number"}})"},
    {"hue", R"({"type":"object"})"},
    {"at", R"({"type":"array","items":{"type":"number"}})"},
    {"only", kString},
    {"force", R"({"type":"boolean"})"},
    {"volume_lights", R"({"type":"boolean"})"},
    {"map", kString},
    {"stock", R"({"enum":["replace","copy"]})"},
    {"name", kString},
    {"destination", kString},
    {"scale", R"({"type":"number"})"},
    {"shape", kString},
    {"up", kString},
    {"separate_objects", R"({"type":"boolean","description":"import_model: one part per source object, named after it, not one merged model"})"},
    {"keep_positions", R"({"type":"boolean","description":"import_model: place it where the file says, instead of resting it on `at`"})"},
    {"lods", R"({"type":"boolean","description":"import_model: keep the _LOD1+ objects as detail levels of their _LOD0 part"})"},
    {"project", kString},
    {"from", kString},
    {"quality", R"({"enum":["draft","normal","high","ultra"]})"},
    {"path", kString},
    {"ref", kString},
    {"recipe", R"({"type":"object"})"},
    {"start", R"({"type":"object"})"},
};

std::string params_schema(std::span<const ToolParam> params, std::string_view left_out, std::string_view required) {
    std::string out = R"({"type":"object","properties":{)";
    bool        first = true;
    for (const ToolParam& p : params) {
        if (p.name == left_out) continue;
        if (!first) out += ',';
        first = false;
        out.append("\"").append(p.name).append("\":").append(p.schema);
    }
    out += '}';
    if (!required.empty()) out.append(R"(,"required":[")").append(required).append("\"]");
    return out + R"(,"additionalProperties":false})";
}

ToolDef tool(std::string name, std::string title, std::string description, std::string schema, u32 scopes, bool read_only) {
    ToolDef t;
    t.name            = std::move(name);
    t.title           = std::move(title);
    t.description     = std::move(description);
    t.input_schema    = std::move(schema);
    t.required_scopes = scopes;
    t.read_only       = read_only;
    return t;
}

}  // namespace

std::string_view conventions() {
    return kConventions;
}

std::span<const ToolParam> tool_params(std::string_view tool) {
    if (tool == "ec_render") return kRenderParams;
    if (tool == "ec_job") return kJobParams;
    return {};
}

std::vector<ToolDef> make_ec_tools(EcToolHooks config) {
    const Hooks          hooks = std::make_shared<const EcToolHooks>(std::move(config));
    std::vector<ToolDef> tools;

    ToolDef status_tool = tool("ec_status", "Editor status",
        "Orientation in one call: session scopes, the open level, selection, busy state, conventions, limits and which "
        "tools are ready. Example: {} or {\"include\":[\"summary\"]}",
        R"({"type":"object","properties":{"include":{"type":"array","items":{"enum":["summary","issues"]}},)"
        R"("detail":{"enum":["concise","full"]},"skill_hash":{"type":"string"}},"additionalProperties":false})",
        Read, true);
    status_tool.idempotent = true;
    status_tool.call = [hooks](const CallContext& ctx, std::string_view args) { return status(hooks, ctx, args); };
    tools.push_back(std::move(status_tool));

    ToolDef docs = tool("ec_docs", "Agent docs",
        "Several topics, bulk op and read signatures, profiles or a search in one call. Example: {\"topics\":[\"spatial\"],\"ops\":[\"create\"]}",
        R"({"type":"object","properties":{"topics":{"type":"array","items":{"type":"string"},"maxItems":8},)"
        R"("ops":{"type":"array","items":{"type":"string"},"maxItems":20},"reads":{"type":"array","items":{"type":"string"},"maxItems":20},)"
        R"("profile":{"type":"string"},"search":{"type":"string"},"limit":{"type":"integer","minimum":1,"maximum":50},)"
        R"("detail":{"enum":["concise","full"]}},"additionalProperties":false})",
        Read, true);
    docs.read_only  = true;
    docs.idempotent = true;
    docs.call = [hooks](const CallContext& ctx, std::string_view args) {
        return hooks->docs ? hooks->docs(ctx, args).wire() : not_implemented("ec_docs");
    };
    tools.push_back(std::move(docs));

    ToolDef read = tool("ec_read", "Read the level",
        "Up to 16 reads in one call (scene, space, catalog, script, gamemode, validate, history, docs, resource, find, describe). "
        "Example: {\"reads\":[{\"k\":\"scene\",\"op\":\"summary\",\"level\":0}]}",
        R"({"type":"object","properties":{"reads":{"type":"array","minItems":1,"maxItems":16,"items":{"type":"object","required":["k"],)"
        // A new kind stays closed to outside assistants until it is added here; one that reads the user's files asks him first.
        R"("properties":{"k":{"enum":["scene","space","catalog","script","gamemode","validate","history","docs","resource","find","describe","file","bodies","screens","screen_elements","faces","visibility","visibility_from",)"
        R"("asked","find.query","graph_check","map_cost","material.params","mover_path","needs","own_pieces","problems","quest_levels","quest_report",)"
        R"("screen_pictures","screen_places","screen_shapes","values","version.list","view","volume_kinds"]}},)"
        R"("additionalProperties":true}},"if_gen":{"type":"integer","minimum":0}},"required":["reads"],"additionalProperties":false})",
        Read, true);
    read.call = [hooks](const CallContext& ctx, std::string_view args) {
        return hooks->read ? hooks->read(ctx, args).wire() : not_implemented("ec_read");
    };
    tools.push_back(std::move(read));

    ToolDef edit = tool("ec_edit", "Edit the level",
        "The one write: ops, layout and graphs in one undo step, with guard, validate and then-reads. "
        "Example: {\"label\":\"Add spawn\",\"ops\":[{\"op\":\"create\",\"from\":{\"spawn\":\"blue\"},\"at\":[0,0,5]}],\"request_id\":\"a1\"}",
        R"({"type":"object","properties":{"label":{"type":"string"},"select":{"type":"object"},)"
        R"("ops":{"type":"array","maxItems":500,"items":{"type":"object","required":["op"],"properties":{"op":{"type":"string"}},"additionalProperties":true}},)"
        R"("layout":{"type":"object"},"graphs":{"type":"array","items":{"type":"object"}},"guard":{"type":"object"},)"
        R"("validate":{"enum":["auto","full","none"]},"then":{"type":"array","maxItems":8,"items":{"type":"object"}},)"
        R"("dry_run":{"type":"boolean"},"apply_plan":{"type":"string"},"atomic":{"type":"boolean"},"if_version":{"type":"integer"},"if_gen":{"type":"integer","minimum":0},)"
        R"("request_id":{"type":"string","maxLength":128},"return":{"enum":["none","summary","full"]},"proof":{"enum":["full","summary"]}},"additionalProperties":false})",
        Read | Edit, false);
    edit.idempotent = true;
    edit.call = [hooks](const CallContext& ctx, std::string_view args) {
        return hooks->edit_worker ? hooks->edit_worker(ctx, args).wire() : on_main(hooks, ctx, "ec_edit", hooks->edit, args);
    };
    tools.push_back(std::move(edit));

    ToolDef render_tool = tool("ec_render", "Render a view",
        "An image of a top-down, elevation, camera, focus or user (the user's viewport) view; never stalls the editor. "
        "Waits up to wait_ms (default 10000) for a ready frame, else answers pending: retry with collect. "
        "highlight outlines ids; after:\"r:N\" renders r:N's view again and reports the changed area. "
        "views:[{...},...] (up to 4) renders several in one call and answers {done, renders:[...], collect?}; collect also takes a list of ids. "
        "material.preview is material:\"mat:<hex>\" with ball:moving|still|both (default moving): the material on a ball lit as a "
        "moving object where it is used, and/or the object using it as it stands (target picks the object). "
        "Example: {\"view\":\"top_down\",\"region\":\"level\",\"px\":768}",
        params_schema(kRenderParams, hooks->mutant_undeclared_param, {}),
        Read, true);
    render_tool.call = [hooks](const CallContext& ctx, std::string_view args) { return render(hooks, ctx, args); };
    tools.push_back(std::move(render_tool));

    ToolDef job_tool = tool("ec_job", "Jobs",
        "Start, watch, list and cancel bakes, exports, texture encodes and script builds. Play and Export into the game wait for the user's click. "
        "A job refused with E_NEEDS_USER asked him first: when the read {\"k\":\"asked\"} says done, send it again. "
        "list (or status without a job) shows this session's jobs, optionally only one kind or state. "
        "wait (or start with \"wait\":true) holds the call until the job ends and streams progress notifications. "
        "Example: {\"op\":\"start\",\"kind\":\"bake\"}",
        params_schema(kJobParams, hooks->mutant_undeclared_param, "op"),
        Read | Jobs, false);
    job_tool.task = ToolDef::Task::Optional;
    job_tool.call = [hooks](const CallContext& ctx, std::string_view args) { return job(hooks, ctx, args); };
    tools.push_back(std::move(job_tool));

    ToolDef history = tool("ec_history", "History",
        "List, undo, redo, checkpoint and revert agent steps. Example: {\"op\":\"list\",\"limit\":20}",
        R"({"type":"object","properties":{"op":{"enum":["list","undo","redo","checkpoint","revert_to"]},"n":{"type":"integer","minimum":1},)"
        R"("name":{"type":"string"},"limit":{"type":"integer","minimum":1,"maximum":200}},"required":["op"],"additionalProperties":false})",
        Read | Edit, false);
    history.call = [hooks](const CallContext& ctx, std::string_view args) { return on_main(hooks, ctx, "ec_history", hooks->history, args); };
    tools.push_back(std::move(history));

    return tools;
}

}  // namespace echo::mcp

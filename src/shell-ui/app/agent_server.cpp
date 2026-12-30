#include <windows.h>

#include "agent_server.hpp"

#include <chrono>
#include <fstream>
#include <set>

#include <imgui.h>

#include <echo/foundation/app_data.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/mcp/client.hpp>
#include <echo/mcp/ec_tools.hpp>
#include <echo/mcp/frame_wait.hpp>
#include <echo/mcp/json.hpp>
#include <echo/mcp/platform.hpp>
#include <echo/persistence/project.hpp>
#include <ui/assistant_ask.hpp>
#include <ui/material_ball.hpp>
#include <ui/new_map_choices.hpp>
#include <ui/shell_layout.hpp>

#include "agent/agent_docs.hpp"
#include "agent/agent_panel.hpp"
#include "agent/content.hpp"
#include "agent/op_registry.hpp"
#include "agent/script_graphs.hpp"
#include "agent/tool_render.hpp"
#include "agent/tools.hpp"
#include "bake_ui.hpp"
#include "commands.hpp"
#include "editors/canvas_editor.hpp"
#include "graph_panel.hpp"
#include "material_surface.hpp"
#include "component_suggestions.hpp"
#include "object_templates.hpp"
#include "panels.hpp"
#include "play_panel.hpp"
#include "viewport_tools.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "validation_panel.hpp"
#include "ui_kit.hpp"
#include "ui_mode.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

using namespace std::chrono_literals;

constexpr u16 kDefaultPort = 47615;

// Set by every post, so the frame wait runs the item at once.
struct WorkEvent {
    HANDLE handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    WorkEvent() = default;
    WorkEvent(const WorkEvent&) = delete;
    WorkEvent& operator=(const WorkEvent&) = delete;
    ~WorkEvent() { if (handle) CloseHandle(handle); }
};

struct AgentServer {
    WorkEvent                      work;   // declared before the queue, whose wake signals it
    mcp::MainQueue                 main;
    std::unique_ptr<agent::Bridge> bridge;   // declared before the server, so the server stops first
    std::unique_ptr<agent::PreviewCaptureDevice> capture_device;
    std::unique_ptr<agent::RenderService>        renders;   // reads the bridge's snapshot, so it goes before it
    std::unique_ptr<mcp::Server>   server;
    std::string                  token;
    std::filesystem::path        config;
};

std::unique_ptr<AgentServer> g_agent;   // null while off
std::string                  g_agent_error;
int                          g_scope_choice = 1;   // 0 read, 1 read and edit, 2 read, edit and run jobs
bool                         g_allow_play = false;
bool                         g_connected = false;   // as of the last pump
bool                         g_gap_ran_items = false;   // the frame wait ran items since the last pump

// MCP_DESIGN 15.2: the first session of each client this run raises a notice, so a connection is never silent.
struct ConnectNotice {
    std::string                           client;
    std::chrono::steady_clock::time_point until;
};
std::set<std::string>      g_announced_clients;
std::vector<ConnectNotice> g_connect_notices;

u32 chosen_scopes() {
    u32 scopes = mcp::Read;
    if (g_scope_choice >= 1) scopes |= mcp::Edit;
    if (g_scope_choice >= 2) scopes |= mcp::Jobs;
    if (g_allow_play) scopes |= mcp::Play;
    return scopes;
}

// material.preview's shot: a library material through its graph, a game material by its key alone. With no target, the
// first object drawing the material is lit (Moving) or framed (Still); else the ball is lit in front of the camera.
Result<agent::BallView> material_ball_view(Shell& s, u64 key, bool still, std::optional<ActorId> target) {
    if (!s.renderer) return std::vector{agent::agent_error("E_RENDER", "the viewport's renderer is not running", "Open a level in the editor.")};
    if (!target) {
        const std::vector<ActorId> users = material_user_actors(s.controller, key);
        if (!users.empty()) target = users.front();
    }
    ui::BallRequest req{{}, 0, still ? ui::BallKind::Still : ui::BallKind::Moving, target, std::nullopt};
    if (!target) req.at = s.viewport.drawn_camera.eye;
    std::optional<Result<ui::BallShot>> shot;
    for (const ui::MaterialSummary& m : library_rows(s.controller)) {
        if (m.key != key) continue;
        req.material = m.id;
        shot = ui::ball_shot(s.controller, *s.renderer, req);
        break;
    }
    if (!shot) shot = ui::key_ball_shot(*s.renderer, key, false, req);
    if (!shot->ok()) return std::vector<Diagnostic>(shot->diagnostics().begin(), shot->diagnostics().end());
    ui::BallShot& done = shot->value();
    return agent::BallView{done.camera, std::move(done.options), done.approximate, std::move(done.why)};
}

// {port, token, pid, version}, owner-only: the stdio shim discovers the editor from it, so a client configured once
// keeps working across new tokens and port fallbacks.
bool write_runtime_file(const AgentServer& a, u16 port, std::string& error) {
    return mcp::write_private_file(a.config, mcp::serialize_runtime_info({port, a.token, mcp::current_process_id(), ECHO_VERSION}), error);
}

// The start window would cover the map the assistant has just opened.
void close_start_window(Shell& s) {
    if (window_is_open("maps")) close_window(s);
}

// The taskbar button blinks once per question: with the editor minimised or behind another program nobody sees it.
void flash_for_new_question(const agent::ApprovalQueue& queue) {
    static u32 flashed = 0;
    u32        newest = 0;
    if (!queue.idle()) {
        for (const agent::ApprovalQueue::Ticket& t : queue.awaiting()) newest = std::max(newest, t.id);
    }
    const auto window = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
    const bool asks = newest > flashed || ui::assistant_asks().unshown != nullptr;
    flashed = newest;
    if (!asks || GetForegroundWindow() == window) return;
    FLASHWINFO flash{sizeof flash, window, FLASHW_TRAY | FLASHW_TIMERNOFG, 0, 0};
    FlashWindowEx(&flash);
}

void start_agent_server(Shell& s) {
    auto agent    = std::make_unique<AgentServer>();
    agent->token  = mcp::make_token();
    agent->config = user_settings_file("mcp.json");
    // WaitMessage (minimised window) must wake when a call needs the main thread.
    agent->main.set_wake([event = agent->work.handle, thread = GetCurrentThreadId()] {
        SetEvent(event);
        PostThreadMessageW(thread, WM_NULL, 0, 0);
    });

    mcp::Server::Options options;
    options.port           = kDefaultPort;
    options.token          = agent->token;
    options.default_scopes = chosen_scopes();
    options.version        = ECHO_VERSION;
    const agent::Docs& docs = agent::docs();
    mcp::EcToolHooks   hooks;
    hooks.main          = &agent->main;
    agent->bridge       = std::make_unique<agent::Bridge>(s.controller, agent->main);
    agent->bridge->costs().set_file(user_settings_file("agent_costs.tsv"));
    agent::install_agent_hooks(hooks, *agent->bridge);
    agent::Bridge* const bridge = agent->bridge.get();
    // Docs text names its ids like every result does (FWR-96): the hook answers only with a GatedResult.
    agent::install_docs_hook(hooks, [&docs, bridge](const mcp::CallContext&, std::string_view args) {
        return agent::gated(*bridge, docs.call(args), agent::NameOn::Main);
    });
    options.instructions            = agent::gated_text(*bridge, docs.instructions, agent::NameOn::Here);
    options.resources_json          = agent::gated_text(*bridge, docs.resources_json(), agent::NameOn::Here);
    options.resource_templates_json = agent::gated_text(*bridge, docs.resource_templates_json(), agent::NameOn::Here);
    options.prompts_json            = agent::gated_text(*bridge, docs.prompts_json(), agent::NameOn::Here);
    hooks.docs_hash = docs.hash;
    options.on_session_end = [bridge = agent->bridge.get()](const std::string& session) { bridge->approvals().cancel_session(session); };
    hooks.limits        = options;
    agent::RenderService* render_resources = nullptr;
    if (s.renderer) {
        agent->bridge->set_live_scene(&s.renderer->live_scene());
        agent->capture_device = std::make_unique<agent::PreviewCaptureDevice>(*s.renderer);
        agent->renders        = std::make_unique<agent::RenderService>(*agent->capture_device,
                                                                       [bridge = agent->bridge.get()] { return bridge->snapshot(); },
                                                                       [&s] { return std::optional<render::FlyCamera>(s.viewport.drawn_camera); },
                                                                       [&s](u64 key, bool still, std::optional<ActorId> target) {
                                                                           return material_ball_view(s, key, still, target);
                                                                       });
        hooks.capture         = agent->renders.get();
        render_resources      = agent->renders.get();
    }
    mcp::ResourceProvider resources = [&docs, bridge, render_resources](std::string_view uri) -> std::optional<mcp::ContentBlock> {
        if (std::optional<mcp::ContentBlock> page = docs.resource(uri)) {
            if (page->kind == mcp::ContentBlock::Text) page->data_or_uri = agent::gated_text(*bridge, page->data_or_uri, agent::NameOn::Main);
            return page;
        }
        return render_resources ? render_resources->resource(uri) : std::nullopt;
    };
    mcp::PromptProvider prompts = [&docs, bridge](std::string_view name, std::string_view args) {
        std::optional<std::string> prompt = docs.prompt(name, args);
        if (prompt) *prompt = agent::gated_text(*bridge, *prompt, agent::NameOn::Main);
        return prompt;
    };

    Status why;
    agent->server = mcp::Server::start(options, mcp::make_ec_tools(std::move(hooks)), std::move(resources), std::move(prompts), why);
    if (!agent->server) {
        g_agent_error = why.diagnostics().empty() ? "The agent server did not start." : why.diagnostics().front().message;
        return;
    }
    std::string file_error;
    if (!write_runtime_file(*agent, agent->server->stats().port, file_error)) {
        // Without the runtime file no client can find the server, so it does not stay on.
        agent->main.close();
        agent->server->stop();
        g_agent_error = "The agent server could not write its runtime file: " + file_error;
        return;
    }
    g_agent_error.clear();
    g_agent = std::move(agent);
}

// The client launches the shim, which reads the port and token itself: nothing here changes between enables.
std::string client_config_snippet() {
    std::wstring exe(32768, L'\0');
    exe.resize(GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size())));
    mcp::Json server = mcp::Json::object();
    server.set("command", path_utf8(std::filesystem::path(exe).parent_path() / L"echoconstruct-mcp.exe"));
    mcp::Json args = mcp::Json::array();
    if (g_agent->config != app_data_root() / L"mcp.json") {
        args.push("--runtime-file");
        args.push(path_utf8(g_agent->config));
    }
    server.set("args", std::move(args));
    mcp::Json root = mcp::Json::object();
    root.set("mcpServers", mcp::Json::object()).set("echoconstruct", std::move(server));
    return root.dump();
}

}  // namespace

void pump_agent_server() {
    if (!g_agent) return;
    const agent::FramePump mode = std::exchange(g_gap_ran_items, false) ? agent::FramePump::BookkeepingOnly : agent::FramePump::Items;
    g_agent->bridge->pump(g_agent->bridge->controller(), 2ms, mode);
    agent::start_waiting_jobs(g_agent->bridge->controller());
    for (std::string& client : g_agent->server->take_connected_clients()) {
        if (g_announced_clients.insert(client).second) g_connect_notices.push_back({std::move(client), std::chrono::steady_clock::now() + 12s});
    }
    if (g_agent->renders) g_agent->renders->pump();
    flash_for_new_question(g_agent->bridge->approvals());
    g_connected = g_agent->server->stats().sessions > 0;
}

bool assistant_connected() { return g_connected; }

bool wait_frame_running_agent_items(void* frame, std::chrono::steady_clock::time_point until) {
    static const mcp::FrameWaitOptions options = agent::Bridge::frame_wait_options();
    const auto run_one = [] { return g_agent && g_agent->bridge->pump_gap_item(); };
    const mcp::FrameWait w = mcp::wait_frame_running_items(frame, g_agent ? g_agent->work.handle : nullptr, until, run_one, options);
    if (w.items_run > 0) g_gap_ran_items = true;
    return w.frame_ready;
}

bool agent_server_running() {
    return g_agent != nullptr;
}

void stop_agent_server() {
    agent::clear_content_jobs();   // its Play jobs read statics that die before this table would
    g_connected = false;
    if (!g_agent) return;
    // Close the queue first: a worker waiting on the main thread then returns instead of holding up the join.
    g_agent->main.close();
    g_agent->server->stop();
    mcp::remove_runtime_file_if_ours(g_agent->config, mcp::current_process_id(), g_agent->token);
    g_agent.reset();
}

namespace {

// MCP_DESIGN 8.7: the non-modal bar shown while a sliced ec_edit call holds the edit lock.
void draw_apply_progress(agent::Bridge& bridge) {
    const std::optional<agent::Bridge::EditProgress> progress = bridge.edit_progress();
    if (!progress || progress->total == 0) return;
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f, viewport->WorkPos.y + 8.f), ImGuiCond_Always, ImVec2(0.5f, 0.f));
    ImGui::SetNextWindowBgAlpha(0.92f);
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                                        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDocking;
    if (kit::Begin(kit::label("##agent_apply_progress"), nullptr, kFlags)) {
        kit::Text(kit::format("Agent applying %zu edits (%s)...", progress->total, progress->label.c_str()));
        const float fraction = static_cast<float>(progress->done) / static_cast<float>(progress->total);
        char        overlay[48];
        std::snprintf(overlay, sizeof overlay, "%zu / %zu", progress->done, progress->total);
        kit::ProgressBar(fraction, ImVec2(260.f, 0.f), kit::opt_text(overlay));
        ImGui::SameLine();
        if (kit::Button("Cancel##agent_apply")) bridge.cancel_edit();
        kit::SetItemTooltip("Stop, and undo everything the assistant changed in this step.");
        kit::TextDisabled("Your edits wait until it finishes; the camera and selection still work.");
    }
    ImGui::End();
}

void draw_connect_notices(Shell& s) {
    std::erase_if(g_connect_notices, [](const ConnectNotice& n) { return std::chrono::steady_clock::now() >= n.until; });
    if (g_connect_notices.empty()) return;
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x - 12.f, viewport->WorkPos.y + 8.f), ImGuiCond_Always, ImVec2(1.f, 0.f));
    ImGui::SetNextWindowBgAlpha(0.92f);
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                                        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDocking;
    if (kit::Begin(kit::label("##agent_connect_notice"), nullptr, kFlags)) {
        const u32   scopes = chosen_scopes();
        const char* may    = scopes & mcp::Jobs ? "read and edit this map, and finish lighting or import" : scopes & mcp::Edit ? "read and edit this map" : "read this map";
        for (std::size_t i = 0; i < g_connect_notices.size(); ++i) {
            const std::string& client = g_connect_notices[i].client;
            ImGui::PushID(static_cast<int>(i));
            kit::Text(kit::format("An AI assistant connected: %s", client.empty() ? "an app without a name" : client.c_str()));
            kit::TextDisabled(kit::format("It may %s. Undo takes back what it does.", may));
            if (new_layout()) {
                if (kit::Button("Show what it does", kit::Kind::Secondary, kit::Size::Sm)) open_tool(s, "assistant");
                ImGui::SameLine();
            }
            if (kit::Button("Dismiss", kit::Kind::Secondary, kit::Size::Sm)) g_connect_notices[i].until = {};
            ImGui::PopID();
        }
    }
    ImGui::End();
}

}  // namespace

void install_agent_services(Shell& s) {
    agent::TemplateServices templates;
    templates.find_kind = [&s](std::string_view name) -> std::optional<CsNameHash> {
        refresh_stock_census(s);
        const ObjectKind* kind = kind_named(name);
        return kind ? std::optional<CsNameHash>(kind->system) : std::nullopt;
    };
    templates.create = [&s](CsNameHash kind, const Trs& at) {
        const Status      made = create_from_loaded_template(s, kind, at);
        const ObjectKind* placed = requirements_for(kind);
        if (!made.ok() || placed == nullptr || placed->why_not_alone.empty()) return made;
        std::vector<Diagnostic> notes(made.diagnostics().begin(), made.diagnostics().end());
        notes.push_back({Severity::Warning, "OBJECT.NOT_ALONE", std::string(placed->why_not_alone), {}, {}});
        return Status(std::move(notes));
    };
    templates.missing_required = [&s](const model::Actor& actor, CsNameHash kind) {
        refresh_stock_census(s);
        return missing_required(actor, kind);
    };
    templates.kind_refusals = [&s](const model::Actor& actor, CsNameHash kind) {
        refresh_stock_census(s);
        return kind_refusals(actor, kind);
    };
    templates.requirements = [&s](const model::Actor& actor) {
        refresh_stock_census(s);
        return requirements_text(actor);
    };
    templates.ready = [&s](std::string_view name) { return template_ready(s, name); };
    agent::set_template_services(std::move(templates));
    agent::ScriptServices scripts;
    scripts.map_name = [](const ui::EditorController& c) { return c.session().export_map_name(); };
    agent::set_script_services(std::move(scripts));
    agent::ContentServices content;
    content.kinds = [&s]() -> std::optional<std::vector<agent::KindRow>> {
        refresh_stock_census(s);
        if (stock_census_state() != CensusState::Ready) return std::nullopt;
        std::vector<agent::KindRow> rows;
        for (const ObjectKind& kind : object_kinds()) {
            agent::KindRow& row = rows.emplace_back(agent::KindRow{kind.name, kind.description, {}});
            for (const ComponentNeed& need : kind.required) row.required.push_back(need.name);
        }
        return rows;
    };
    content.starters = [] { return graph_starter_library(); };
    content.patterns_folder = [] { return user_settings_file("patterns"); };
    content.patterns_saved  = [] { reload_my_patterns(); };
    content.graphs   = [&s] { return static_cast<const script::GraphStore*>(s.session().graphs().get()); };
    content.missing_components = [](const model::Actor& actor) -> std::optional<ui::MissingComponents> {
        if (stock_census_state() != CensusState::Ready) return std::nullopt;
        return census_missing(actor);
    };
    content.bake_issues    = [&s] { return bake_issues(s); };
    content.unbaked_imports = [&s] {
        const std::span<const ActorId> unbaked = unbaked_imports(s);
        return std::vector<ActorId>(unbaked.begin(), unbaked.end());
    };
    content.project_folder = [&s] {
        const std::filesystem::path& project = s.session().project_path();
        return project.empty() ? std::filesystem::path{} : project.parent_path() / "Exports";
    };
    content.install_root = [] { return game_folder(); };
    content.game_discovery = [] { return game_discovery(); };
    content.quest_data   = [&s] { return s.settings.quest_packages; };
    content.corpus_root  = [&s] { return s.settings.corpus; };
    content.props        = [&s] {
        agent::PropPalette palette;
        if (s.settings.corpus.empty()) {
            palette.state = agent::PropPalette::State::Failed;
            palette.why   = "no game folder is set, so there are no stock levels to read (Settings, Game folder)";
            return palette;
        }
        if (!content_index_ready(s)) return palette;
        palette.why   = content_index_problem();
        palette.state = palette.why.empty() ? agent::PropPalette::State::Ready : agent::PropPalette::State::Failed;
        if (palette.why.empty()) palette.entries = &content_entries();
        return palette;
    };
    content.roster       = [&s] { return s.settings.roster; };
    content.request_bake = [&s](bool final_quality) {
        Status status;
        if (!bake_available(s)) {
            status.add(Diagnostic{Severity::Blocking, "E_UNAVAILABLE", bake_unavailable_reason(s), {}});
            return status;
        }
        request_bake(s, final_quality ? bakes::BakeQuality::Final : bakes::BakeQuality::Preview);
        return status;
    };
    content.request_rebake = [&s](std::string_view only) {
        return only == "selected" ? request_rebake(s, bakes::RebakeMode::Selected, "selected objects only")
               : only == "new"    ? request_rebake(s, bakes::RebakeMode::NewOnly, "new objects only")
                                  : request_rebake(s, bakes::RebakeMode::OutOfDate, "out-of-date objects only");
    };
    content.bake_running = [&s] { return s.bake && s.bake->status().badge == ui::LightingBadge::Baking; };
    content.bake_progress = [&s] { return s.bake ? s.bake->status().progress.value_or(0.f) : 0.f; };
    content.cancel_bake      = [&s] { return cancel_bake(s); };
    content.cancel_probe_fit = [] { return cancel_probe_fit(); };
    content.cancel_lighting_fit = [] { return cancel_lighting_fit(); };
    content.start_lighting_fit = [&s](const UserIntent& intent) { return run_solve_lighting_command(s, intent); };
    content.lighting_fit_outcome = [] { return lighting_fit_outcome(); };
    content.cancel_probe_check = [] { return cancel_probe_check(); };
    content.start_job = [&s](ui::EditorController& c, ui::JobRequest request, Status& refused) {
        const auto monitor = std::make_shared<ui::PlayMonitor>();
        return s.bake ? ui::start_play_job(c, std::move(request), monitor, refused, *s.bake)
                      : ui::start_play_job(c, std::move(request), monitor, refused);
    };
    content.job_waits_for = [&s] { return job_waits_for(s); };
    content.open_project = [&s](const std::filesystem::path& project) -> Result<agent::ProjectStep> {
        open_project(s, project);   // File > Open: Save / Don't save / Cancel, then the open, reported in the Log
        if (s.session().is_open() && s.session().project_path() == project) {
            close_start_window(s);
            return agent::ProjectStep::Done;
        }
        return Result<agent::ProjectStep>(std::vector<Diagnostic>{agent::agent_error(
            "E_NOT_OPENED", "The map did not open: the user chose Cancel when asked about unsaved changes, or the file could not be read (the editor's Log says which)")});
    };
    content.open_autosave = [&s](const std::filesystem::path& project) -> Result<agent::ProjectStep> {
        if (!resolve_unsaved(s)) return agent::ProjectStep::Cancelled;   // the same Save / Don't save / Cancel as File > Open
        const Status recovered = recover_autosave_now(s, persist::autosave_path_for(project), project);
        if (!recovered.ok()) return Result<agent::ProjectStep>(std::vector<Diagnostic>(recovered.diagnostics().begin(), recovered.diagnostics().end()));
        log(s, LogLevel::Warning, path_utf8(project.filename()) + " was opened from its autosave for the assistant. Save to replace the map file.");
        close_start_window(s);
        return agent::ProjectStep::Done;
    };
    content.new_project = [&s](std::string_view from, std::string_view name) -> Result<agent::ProjectStep> {
        std::string start(from);
        if (start == "blank:") start += ui::blank_template_key(ui::blank_kinds().front(), ui::BlankStart::OpenFloor);
        const Status made = create_new_map(s, start, name);   // an invalid name is healed, as in the start window
        if (!made.ok()) return Result<agent::ProjectStep>(std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end()));
        for (const Diagnostic& d : made.diagnostics()) {
            if (d.code == "UI.NEW.CANCELLED") return agent::ProjectStep::Cancelled;
        }
        close_start_window(s);
        return agent::ProjectStep::Done;
    };
    content.text_donor         = ui::inspect::canvas::text_donor;
    content.stock_canvas_bytes = ui::inspect::canvas::stock_canvas_bytes;
    agent::set_content_services(std::move(content));
}

void draw_agent_windows(Shell& s) {
    if (!g_agent) return;
    if (new_layout()) agent::ask_agent_approvals(s, g_agent->bridge->approvals());
    else agent::draw_agent_approvals(s, g_agent->bridge->approvals());
    agent::ask_assistant_question(s);
    draw_apply_progress(*g_agent->bridge);
    draw_connect_notices(s);
    agent::draw_framed_view_chip(s.controller);
}

namespace {

// Settings > Assistant and the Assistant window, which can be as narrow as 300.
void draw_assistant(Shell& s, bool fill_height) {
    bool enabled = g_agent != nullptr;
    if (kit::Checkbox(kit::label("Let an AI assistant work in the editor"), &enabled)) {
        if (enabled) start_agent_server(s);
        else stop_agent_server();
    }
    kit::TextUnformatted("A new assistant may");
    ImGui::SetNextItemWidth(std::min(ImGui::GetContentRegionAvail().x, px(300)));
    static const ui::UserText kScopeLabels[] = {"Read only", "Read and edit", "Read, edit, finish lighting and import"};
    bool scopes_changed = kit::Combo(kit::label("##assistant_may"), &g_scope_choice, kScopeLabels);
    scopes_changed |= kit::Checkbox(kit::label("It may ask to Play or Export"), &g_allow_play);
    kit::SetItemTooltip("You say yes or no each time.");
    kit::Checkbox(kit::label("It may replace files without asking"), &ui::assistant_asks().may_replace);
    kit::SetItemTooltip("Off: you're asked each time it would write over a file or a saved material or prefab. Off again after a restart.");
    if (scopes_changed && g_agent) g_agent->server->set_default_scopes(chosen_scopes());

    if (g_agent) {
        const mcp::Server::Stats st = g_agent->server->stats();
        kit::TextWrapped(kit::format("Ready on this PC, port %u. %u assistant%s connected, %u step%s running.", unsigned(st.port), st.sessions,
                    st.sessions == 1 ? "" : "s", st.calls_in_flight, st.calls_in_flight == 1 ? "" : "s"));
        for (const std::string& client : g_agent->server->session_clients())
            kit::BulletText(kit::format("%s", client.empty() ? "an app without a name" : client.c_str()));
        if (kit::Button("Copy the connection settings")) ImGui::SetClipboardText(client_config_snippet().c_str());
        kit::SameLineIfFits(kit::ButtonWidth("Disconnect all"));
        if (kit::Button("Disconnect all")) g_agent->server->revoke_all();
        kit::SubHeading("Activity");
        const std::string last_step(s.controller.undo_label());
        if (last_step.starts_with("Agent: ") && kit::Button("Undo the assistant's last change")) run_command(s, Command::Undo);
        const float line = ImGui::GetTextLineHeightWithSpacing();
        agent::draw_agent_activity(*g_agent->bridge, fill_height ? std::max(ImGui::GetContentRegionAvail().y, line * 5) : line * 8);
    } else if (!g_agent_error.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, tok::warn);
        kit::TextWrapped(kit::format("%s", g_agent_error.c_str()));
        ImGui::PopStyleColor();
    } else {
        ImGui::PushTextWrapPos(0.f);
        kit::TextDisabled("Off. An AI assistant is an app such as Claude that can build in your map when you ask it to. You don't need one. Only apps on this PC can connect.");
        ImGui::PopTextWrapPos();
    }
}

const ToolWindowRegistration kAssistantWindow({.id = "assistant", .title = "Assistant", .icon = ICON_LC_BOT, .group = kToolsCheck, .order = 3,
                                               .size = {360, 420}, .least = {300, 240}, .body = [](Shell& s) { draw_assistant(s, true); },
                                               .needs_map = false});

}  // namespace

void draw_agent_server_setting(Shell& s) { draw_assistant(s, false); }

}  // namespace echo::shell

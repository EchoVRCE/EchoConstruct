// echo_ops: runs agent ops on a project without the editor's window or GPU. Each line of the ops file goes through
// the same MCP tools (ec_edit, ec_read, ec_history, ...) the editor's agent server exposes, then the project is saved
// and exported through the editor's own save and export paths.
#include <windows.h>
#include <objbase.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <echo/assembler/canvas_stage.hpp>
#include <echo/mcp/ec_tools.hpp>
#include <echo/mcp/json.hpp>
#include <echo/mcp/main_queue.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/kept_bakes.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/graph_starters.hpp>
#include <echo/spec-registry/registry.hpp>
#include <ui/controller.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/gamemode_screen.hpp>
#include <ui/map_builder.hpp>
#include <ui/map_templates.hpp>
#include <ui/new_map_finish.hpp>
#include <ui/play_job.hpp>
#include <ui/preflight.hpp>
#include <ui/screen_edits.hpp>
#include <ui/screen_model.hpp>
#include <ui/script_export.hpp>
#include "agent/bridge.hpp"
#include "agent/content.hpp"
#include "agent/graph_files.hpp"
#include "agent/op_registry.hpp"
#include "agent/script_graphs.hpp"
#include "agent/tools.hpp"
#include "editors/canvas_editor.hpp"
#include "../../tests/scratch_guard.hpp"

namespace fs = std::filesystem;
using namespace echo;
using namespace std::chrono_literals;
using mcp::Json;

namespace {

bool g_mutant_no_dispatch = false;   // must-fail: edits are answered "ok" without reaching the op dispatch
bool g_mutant_map_keeps_keys = false;   // must-fail: --map exports without moving the attached graphs

std::string first_message(const Status& s) { return s.diagnostics().empty() ? std::string() : s.diagnostics().front().message; }

struct Sources {
    fs::path corpus, roster, install;
};

// The game's screens, which screen steps read and copy.
void read_stock_screens(const fs::path& corpus) {
    static std::map<u64, std::vector<u8>> screens;
    static ui::ScreenModelCache           views([](u64 id) -> const std::vector<u8>* {
        const auto it = screens.find(id);
        return it != screens.end() ? &it->second : nullptr;
    });
    screens.clear();
    views.clear();
    std::vector<u64> ids;
    for (const auto& [id, file] : canvas_files(corpus)) {
        std::ifstream in(file, std::ios::binary);
        if (!in) continue;
        screens.emplace(id, std::vector<u8>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()));
        ids.push_back(id);
    }
    ui::screen_edits::set_canvas_source([](u64 id) -> std::optional<std::vector<u8>> {
        const auto it = screens.find(id);
        return it != screens.end() ? std::optional(it->second) : std::nullopt;
    }, std::move(ids));
    ui::gamemode::set_screen_view_source([](const model::Document& doc, u64 shown) { return views.view(doc, shown); });
}

struct Runner {
    ui::EditorController           c;
    mcp::MainQueue                 queue;
    std::unique_ptr<agent::Bridge> bridge;
    std::vector<mcp::ToolDef>      tools;
    Sources                        sources;

    void wire(const Sources& src) {
        sources = src;
        const fs::path names = src.roster.parent_path().parent_path() / "recon" / "name_recovery";
        ui::HeadlessOptions options;
        options.corpus      = src.corpus;
        options.roster      = src.roster;
        options.symbol_pool = names / "symbol_pool.txt";
        options.level_names = names / "level_names.json";
        c.session().set_corpus(src.corpus);
        ui::load_headless_sources(c.session(), options);
        // The app's own symbol table, beside the exe as the app reads it: without it models and materials the pool
        // does not name come back as hex ids.
        if (const fs::path symbols = ui::executable_dir() / "echo_symbols.tsv"; fs::exists(symbols)) c.session().add_echo_symbols(symbols);
        read_stock_screens(src.corpus);
        ui::set_proof_corpus(src.corpus);
        ui::set_editor_script_proof([](const script::AuthoredGraph& graph, const script::GeneratedModule& module) {
            return ui::ledger_script_proof(ui::script_proof_ledger())(graph, module);
        });
        ui::EditOps ops;
        ops.remove   = [](const model::Document& d, std::span<const ActorId> ids) { return persist::author_delete_and_unpin(d, ids); };
        ops.reparent = [](const model::Document& d, std::span<const ActorId> ids, ActorId parent) { return persist::author_reparent(d, ids, parent); };
        ops.compound = [](std::vector<persist::AuthoredCommand> parts, std::string label) { return persist::author_compound(std::move(parts), std::move(label)); };
        // As the app wires them (edit_wiring.cpp): new screens are copies of a stock one, and placed objects (trigger
        // volumes, ambient sounds) come from a template.
        const auto map_name = [this] { return c.session().map_name().empty() ? c.session().settings().level_name : c.session().map_name(); };
        ops.duplicate = [map_name](const model::Document& d, std::span<const ActorId> ids) { return persist::author_duplicate(d, ids, map_name()); };
        ops.add_template = [map_name](const model::Document& d, const persist::ActorTemplate& copy, const ui::Transform& at) {
            return persist::author_add(d, copy, at, map_name());
        };
        c.set_edit_ops(std::move(ops));
        const ui::ScriptProvider graphs = [this](const model::Document& d, std::string_view map_name) {
            return ui::script_provider(ui::session_script_source(c.session(), ui::snapshot_graphs(*c.session().graphs())))(d, map_name);
        };
        c.set_map_builder(ui::make_map_builder({src.install, "echo_ops", graphs}));
    }

    // After the document opens: the bridge reads the open level.
    void start_agent() {
        bridge = std::make_unique<agent::Bridge>(c, queue);
        mcp::EcToolHooks hooks;
        hooks.main = &queue;
        agent::install_agent_hooks(hooks, *bridge);
        tools = mcp::make_ec_tools(std::move(hooks));
        agent::ContentServices content;
        content.starters = [] { return starters(); };
        content.roster             = [roster = sources.roster] { return roster; };   // stock buttons, kiosks and screens
        content.corpus_root        = [corpus = sources.corpus] { return corpus; };
        content.install_root       = [install = sources.install] { return install; };
        content.text_donor         = ui::inspect::canvas::text_donor;
        content.stock_canvas_bytes = ui::inspect::canvas::stock_canvas_bytes;
        content.props = [] {
            return agent::PropPalette{agent::PropPalette::State::Failed, nullptr,
                                      "echo_ops doesn't list them; duplicate a prop of the map, or place it with the map open in the editor"};
        };
        agent::set_content_services(std::move(content));
    }

    // graph.from_starter and catalog mode_templates read the starters the editor ships (templates\graphs beside the exe).
    static const script::StarterLibrary* starters() {
        static const std::optional<script::StarterLibrary> library = []() -> std::optional<script::StarterLibrary> {
            wchar_t exe[MAX_PATH]{};
            const script::NodeCatalog* catalog = agent::script_node_catalog();
            if (catalog == nullptr || GetModuleFileNameW(nullptr, exe, MAX_PATH) == 0) return std::nullopt;
            Result<script::StarterLibrary> loaded = script::load_starters(fs::path(exe).parent_path() / "templates" / "graphs", *catalog);
            if (!loaded.has_value()) {
                std::fprintf(stderr, "echo_ops: starters not loaded: %s\n", loaded.diagnostics().front().message.c_str());
                return std::nullopt;
            }
            return std::move(loaded.value());
        }();
        return library ? &*library : nullptr;
    }

    Json call(std::string_view name, const std::string& args) {
        const mcp::ToolDef* tool = nullptr;
        for (const mcp::ToolDef& d : tools) {
            if (d.name == name) tool = &d;
        }
        if (tool == nullptr) return refusal("E_TOOL", "no tool named " + std::string(name));
        if (args.find("graph.export_file") != std::string::npos) {   // it answers E_BUSY meanwhile; no window freezes here
            std::optional<Status> ready;
            while (!(ready = agent::game_files_ready(c.session().corpus()))) std::this_thread::sleep_for(100ms);
            if (!ready->ok()) return refusal(ready->diagnostics().front().code, first_message(*ready));
        }
        mcp::CallContext ctx;
        ctx.session = "echo_ops";
        ctx.client  = "echo_ops";
        ctx.scopes  = mcp::Read | mcp::Edit | mcp::Jobs;
        const auto give_up = std::chrono::steady_clock::now() + 2min;
        for (;;) {
            std::future<mcp::ToolResult> pending = std::async(std::launch::async, [tool, ctx, args] { return tool->call(ctx, args); });
            while (pending.wait_for(1ms) != std::future_status::ready) bridge->pump(c, 2ms);
            const mcp::ToolResult r = pending.get();
            Json out = Json::parse(r.json).value_or(Json::object());
            if (r.is_error) out.set("is_error", true);
            // A step whose game level is still loading changed nothing: nobody is here to repeat it.
            const Json& code = out["error"]["code"];
            const bool  busy = code.is_string() && code.as_string() == "E_BUSY" && out["doc_unchanged"].as_bool();
            if (!busy || std::chrono::steady_clock::now() > give_up) return out;
            std::this_thread::sleep_for(500ms);
        }
    }

    static Json refusal(std::string code, std::string message) {
        Json out = Json::object();
        out.set("is_error", true);
        out.set("code", std::move(code));
        out.set("message", std::move(message));
        return out;
    }
};

bool needs_gpu(std::string_view tool, const Json& args) {
    if (tool == "ec_render") return true;
    if (tool != "ec_job" || !args["kind"].is_string()) return false;
    const std::string& kind = args["kind"].as_string();
    return kind.starts_with("bake") || kind == "probe_fit" || kind == "play" || kind == "play_stage_only";
}

bool failed(std::string_view tool, const Json& reply) {
    if (reply["is_error"].as_bool()) return true;
    if (tool == "ec_edit") return !reply["ok"].as_bool();
    if (tool == "ec_read") {
        for (const Json& r : reply["results"].items()) {
            if (r.find("error") != nullptr) return true;
        }
    }
    return false;
}

// One ops-file line: {"op":...} is an ec_edit op, {"k":...} an ec_read entry, {"tool":"ec_x","args":{...}} any tool.
Json run_line(Runner& r, const Json& line, std::string& tool) {
    std::string args;
    if (line.find("tool") != nullptr) {
        tool = line["tool"].as_string();
        args = line.find("args") != nullptr ? line["args"].dump() : std::string("{}");
    } else if (line.find("k") != nullptr) {   // first: a read may carry an "op" of its own
        tool = "ec_read";
        args = R"({"reads":[)" + line.dump() + "]}";
    } else if (line.find("op") != nullptr) {
        tool = "ec_edit";
        args = R"({"label":"echo_ops","return":"full","ops":[)" + line.dump() + "]}";
    } else {
        tool = "?";
        return Runner::refusal("E_ARGS", R"(a line is {"op":...}, {"k":...} or {"tool":"ec_...","args":{...}})");
    }
    if (const Json parsed = Json::parse(args).value_or(Json::object()); needs_gpu(tool, parsed)) {
        const std::string what = parsed["kind"].is_string() ? tool + " " + parsed["kind"].as_string() : tool;
        return Runner::refusal("E_NEEDS_GPU", what + " needs the renderer or GPU, which echo_ops does not create; open the project in the editor for it");
    }
    if (g_mutant_no_dispatch && tool == "ec_edit") return Json::parse(R"({"ok":true})").value_or(Json::object());
    return r.call(tool, args);
}

struct Job {
    Sources     src;
    fs::path    project, ops, save_as, export_dir;
    std::string map;
    bool        save{};
    std::string start, name;   // --new: "blank:<template key>" or "level:<stock level>", and the new map's name
    fs::path    quest_data;    // set: the export writes the Quest files as well
};

// --map renames the map, so the attached graphs move to its keys, as Save as does for the app.
Status follow_export_map(ui::EditorController& c, const std::string& map) {
    const script::GraphStore* store = c.session().graphs().get();
    if (store == nullptr || map.empty() || g_mutant_map_keeps_keys) return {};
    return ui::gamemode::follow_map_rename(c, *store, agent::script_map_name(c), map);
}

// Maps > New's Create for a blank template or a copy of a game level.
Status new_map(Runner& r, const Job& job) {
    const auto refuse = [](std::string why) { return Status({{Severity::Blocking, "UI.NEW.TEMPLATE_REFUSED", std::move(why), {}, {}}}); };
    if (job.start.starts_with("level:")) {
        const Status opened = r.c.open_stock_level(job.src.corpus, job.start.substr(6));
        if (!opened.ok()) return opened;
        r.c.session().set_map_name(job.name);
        r.c.start_history_here();
        return {};
    }
    if (!job.start.starts_with("blank:")) return refuse("--new takes blank:<template key> or level:<stock level>, not " + job.start);
    const fs::path file = ui::executable_dir() / "templates" / (job.start.substr(6) + ".tsv");
    const Result<ui::MapTemplate> t = ui::read_template(file);
    if (!t.has_value()) return refuse(file.string() + ": " + t.diagnostics().front().message);
    if (const Status made = ui::create_from_template(r.c, job.src.corpus, t.value(), job.name, t.value().parent); !made.ok()) return made;
    r.c.session().set_rules_preset(t.value().mode);
    r.c.session().set_parent_level(t.value().parent);
    return ui::finish_new_map(r.c, t.value());
}

// The editor's own export for PC and Quest, server file and headset pack included; never into the game's folder.
int export_for_both(ui::EditorController& c, const ui::ExportOptions& options, const Job& job) {
    ui::JobRequest request;
    request.kind = ui::JobKind::Export;
    request.export_options = options;
    request.export_options.install_root = request.install_root = job.src.install;
    request.copy_into_game = false;
    request.bake_before_play = false;
    request.targets = persist::ExportTargets{true, true};
    request.quest_data = job.quest_data;
    request.quest_headset_test_pack = true;
    Status refused;
    const std::unique_ptr<ui::PlayJob> run = ui::start_play_job(c, std::move(request), std::make_shared<ui::PlayMonitor>(), refused);
    if (!run) {
        std::printf("FAIL export: %s\n", first_message(refused).c_str());
        return 1;
    }
    ui::TargetResult pc, quest;
    const auto       drain = [&] {
        const ui::JobUpdate update = run->poll();
        if (update.pc.status != ui::TargetStatus::NotAsked) pc = update.pc;
        if (update.quest.status != ui::TargetStatus::NotAsked) quest = update.quest;
        for (const ui::Issue& issue : update.issues) std::printf("export: %s %s\n", issue.code.c_str(), issue.message.c_str());
    };
    while (!run->done()) {
        drain();
        std::this_thread::sleep_for(50ms);
    }
    drain();
    const bool ok = pc.status == ui::TargetStatus::Written && quest.status == ui::TargetStatus::Written;
    std::printf("%s PC %s, Quest %s, pack %s %s\n", ok ? "exported" : "FAIL export:", pc.path.string().c_str(), quest.path.string().c_str(), quest.pack.string().c_str(), quest.why.c_str());
    return ok ? 0 : 1;
}

// Every line runs; the project is saved and exported only when none failed.
int run_job(const Job& job) {
    Runner r;
    r.wire(job.src);
    const std::string from = job.start.empty() ? job.project.string() : job.start;
    if (const Status opened = job.start.empty() ? r.c.open_project(job.project) : new_map(r, job); !opened.ok() || !r.c.session().is_open()) {
        std::fprintf(stderr, "echo_ops: %s does not open: %s\n", from.c_str(), first_message(opened).c_str());
        return 2;
    }
    r.start_agent();
    std::ifstream in(job.ops, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "echo_ops: cannot read %s\n", job.ops.string().c_str());
        return 2;
    }
    int failures = 0, n = 0;
    for (std::string text; std::getline(in, text);) {
        ++n;
        if (!text.empty() && text.back() == '\r') text.pop_back();
        if (text.find_first_not_of(" \t") == std::string::npos || text[text.find_first_not_of(" \t")] == '#') continue;
        std::string tool;
        const std::optional<Json> line = Json::parse(text);
        const Json reply = line && line->is_object() ? run_line(r, *line, tool) : Runner::refusal("E_ARGS", "line is not a JSON object");
        const bool bad = failed(tool, reply);
        failures += bad;
        std::printf("%s line %d %s %s\n", bad ? "FAIL" : "ok  ", n, tool.c_str(), reply.dump().c_str());
    }
    if (failures) {
        std::printf("echo_ops: %d line(s) failed; nothing saved or exported\n", failures);
        return 1;
    }
    if (job.save || !job.save_as.empty()) {
        const fs::path to = job.save_as.empty() ? job.project : job.save_as;
        if (const Status saved = r.c.save_project(to); !saved.ok()) {
            std::printf("FAIL save %s: %s\n", to.string().c_str(), first_message(saved).c_str());
            return 1;
        }
        std::printf("saved %s\n", to.string().c_str());
    }
    if (!job.export_dir.empty()) {
        ui::ExportOptions options;
        // ec_job export's default name: the map the level's script graphs were attached under.
        options.map_name = job.map.empty() ? agent::script_map_name(r.c) : job.map;
        if (const Status moved = follow_export_map(r.c, job.map); !moved.ok()) {
            std::printf("FAIL export --map %s: %s\n", job.map.c_str(), first_message(moved).c_str());
            return 1;
        }
        options.output   = job.export_dir / ((options.map_name.empty() ? r.c.session().export_map_name() : options.map_name) + ".kfclvl");
        fs::create_directories(job.export_dir);
        if (!job.quest_data.empty()) return export_for_both(r.c, options, job);
        const Result<fs::path> written = r.c.export_map(options);
        for (const Diagnostic& d : written.diagnostics()) std::printf("export: %s %s\n", d.code.c_str(), d.message.c_str());
        if (!written.has_value()) {
            std::printf("FAIL export\n");
            return 1;
        }
        std::printf("exported %s\n", written.value().string().c_str());
    }
    return 0;
}

int g_failures = 0;

bool check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++g_failures;
    return ok;
}

const model::FieldValue* value_of(const model::ComponentInstance& comp, FieldId id) {
    for (const auto& [field, value] : comp.fields) {
        if (field == id) return &value;
    }
    return nullptr;
}

struct Target {
    u64      nodeid{};
    CsNameHash system{};
    FieldId  field{};
    u32      next{};
};

// The first component with a u32 numpooled record field, and a value other than its own.
std::optional<Target> pick_target(const model::Document& doc) {
    for (const model::Actor& a : doc.actors) {
        for (const model::ComponentInstance& comp : a.components) {
            const registry::CrLayout* layout = registry::cr_layout_for_system(comp.system);
            if (layout == nullptr || layout->record == nullptr) continue;
            for (const registry::FieldSpec& f : layout->record->fields) {
                const model::FieldValue* v = f.name == "numpooled" ? value_of(comp, f.id) : nullptr;
                if (v == nullptr || !std::holds_alternative<u32>(v->v)) continue;
                return Target{static_cast<u64>(a.nodeid), comp.system, f.id, std::get<u32>(v->v) == 0xFFFF ? 0x1234u : 0xFFFFu};
            }
        }
    }
    return std::nullopt;
}

std::optional<u32> reopened_value(const Sources& src, const fs::path& project, const Target& t) {
    Runner r;
    r.wire(src);
    if (!r.c.open_project(project).ok()) return std::nullopt;
    for (const model::Actor& a : r.c.document().actors) {
        if (static_cast<u64>(a.nodeid) != t.nodeid) continue;
        for (const model::ComponentInstance& comp : a.components) {
            const model::FieldValue* v = comp.system == t.system ? value_of(comp, t.field) : nullptr;
            if (v != nullptr && std::holds_alternative<u32>(v->v)) return std::get<u32>(v->v);
        }
    }
    return std::nullopt;
}

std::string hex(u64 v) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "0x%llx", static_cast<unsigned long long>(v));
    return buf;
}

// event.mint names "ops_trig" as "ops_evt/ops_trig"; the bare name is what a trigger's Enter takes, so OnEvent and a
// reopened project take it too, and --map moves the graph listening for it.
void bare_event_and_map_checks(const Sources& src, const fs::path& scratch) {
    const fs::path project = scratch / "ops_events.emk2";
    const Result<keys::MapScopedKey> minted = keys::map_scoped("ops_evt", "ops_trig");
    if (!check(minted.has_value(), "echo_ops: ops_evt/ops_trig has a map-scoped key")) return;
    const auto edit = [](Runner& r, const std::string& ops) { return r.call("ec_edit", R"({"label":"selftest","ops":)" + ops + "}"); };
    {
        Runner r;
        r.wire(src);
        if (!check(r.c.open_stock_level(src.corpus, "mpl_arena_a").ok(), "echo_ops: mpl_arena_a opens for the event checks")) return;
        r.c.session().set_map_name("ops_evt");
        r.start_agent();
        const Json made = edit(r, R"([{"op":"event.mint","name":"ops_trig"},{"op":"create","from":{"trigger":{"enter":"ops_trig"}},"at":[0,1,0]}])");
        if (!check(!failed("ec_edit", made), "echo_ops: event.mint ops_trig and a trigger entering it " + made.dump().substr(0, 300))) return;
        const Json listened = edit(r, R"([{"op":"graph.create","graph":"ops_g"},{"op":"graph.add_node","graph":"ops_g","type":"OnEvent","lit":{"event":"ops_trig"}},)"
                                      R"({"op":"graph.attach","graph":"ops_g","actor":"level_host"}])");
        bool bound = false;
        if (const std::shared_ptr<const script::AuthoredGraph> g = r.c.session().graphs() ? r.c.session().graphs()->get("ops_g") : nullptr) {
            for (const script::GraphNode& node : g->nodes) {
                for (const auto& [port, lit] : node.literals) bound = bound || lit.bits == static_cast<u64>(minted.value().hash);
            }
        }
        check(!failed("ec_edit", listened) && bound,
              "echo_ops: OnEvent takes the bare minted name ops_trig as ops_evt/ops_trig " + listened.dump().substr(0, 300));
        const Json unknown = edit(r, R"([{"op":"graph.add_node","graph":"ops_g","type":"OnEvent","lit":{"event":"ops_nope"}}])");
        check(failed("ec_edit", unknown) && unknown.dump().find("E_EVENT_UNKNOWN") != std::string::npos,
              "echo_ops: OnEvent still refuses an unknown bare name E_EVENT_UNKNOWN " + unknown.dump().substr(0, 300));
        if (!check(r.c.save_project(project).ok(), "echo_ops: event project saved")) return;
    }
    Runner r;
    r.wire(src);
    if (!check(r.c.open_project(project).ok() && r.c.session().is_open(), "echo_ops: event project reopens")) return;
    r.start_agent();
    const Json again = edit(r, R"([{"op":"create","from":{"trigger":{"enter":"ops_trig"}},"at":[0,1,4]}])");
    check(!failed("ec_edit", again), "echo_ops: after a reopen a trigger's Enter takes the bare name with no hash clash " + again.dump().substr(0, 300));
    const Status moved = follow_export_map(r.c, "ops_other");
    std::size_t rows = 0;
    if (const script::GraphStore* store = r.c.session().graphs().get()) {
        for (const script::Attached& a : script::attached_scripts(r.c.document(), *store, "ops_other")) rows += a.graph == std::string("ops_g");
    }
    // The script stage's MAP_RENAMED refuses a row this editor attached that the export's map name does not key.
    check(moved.ok() && rows == 1, "echo_ops: --map ops_other moves ops_g to the new map's key (" + std::to_string(rows) + " row(s)) " + first_message(moved));
}

int selftest(const Sources& src, const fs::path& scratch) {
    std::error_code ec;
    if (!echo::test::claim_scratch(scratch, {src.corpus, src.roster})) return 2;
    const fs::path project = scratch / "ops_scratch.emk2";
    std::optional<Target> target;
    {
        Runner r;
        r.wire(src);
        if (!check(r.c.open_stock_level(src.corpus, "mpl_arena_a").ok(), "echo_ops: mpl_arena_a opens")) return 1;
        target = pick_target(r.c.document());
        if (!check(target.has_value(), "echo_ops: mpl_arena_a has a numpooled record field")) return 1;
        if (!check(r.c.save_project(project).ok(), "echo_ops: scratch project saved")) return 1;
    }
    const fs::path edits = scratch / "edits.jsonl";
    std::ofstream(edits) << "# a comment line\n"
                         << R"({"op":"set_fields","id":")" << hex(target->nodeid) << R"(","component":")" << hex(static_cast<u64>(target->system))
                         << R"(","fields":{"numpooled":)" << target->next << "}}\n"
                         << R"({"k":"find","kinds":["actor"],"max":1})" << "\n";
    Job job{src, project, edits, {}, {}, {}, true};
    const int rc = run_job(job);
    check(rc == 0, "echo_ops: set_fields script runs and saves (rc " + std::to_string(rc) + ")");
    const std::optional<u32> reopened = reopened_value(src, project, *target);
    check(reopened == target->next, "echo_ops: set_fields numpooled on " + hex(target->nodeid) + " survives save and reopen (want " +
                                        std::to_string(target->next) + ", got " + (reopened ? std::to_string(*reopened) : std::string("none")) + ")");

    const auto saved_bytes = [&] { return fs::file_size(project, ec); };
    const std::uintmax_t before = saved_bytes();
    const auto before_time = fs::last_write_time(project, ec);
    const fs::path gpu = scratch / "gpu.jsonl";
    std::ofstream(gpu) << R"({"tool":"ec_render","args":{"view":"top_down"}})" << "\n"
                       << R"({"tool":"ec_job","args":{"kind":"bake"}})" << "\n";
    Job gpu_job{src, project, gpu, {}, {}, {}, true};
    const int gpu_rc = run_job(gpu_job);
    check(gpu_rc == 1 && saved_bytes() == before && fs::last_write_time(project, ec) == before_time,
          "echo_ops: ec_render and a bake job refuse (E_NEEDS_GPU), and the refused script saves nothing (rc " + std::to_string(gpu_rc) + ")");
    bare_event_and_map_checks(src, scratch);
    std::printf("%s: %d failure(s)\n", g_failures ? "FAIL" : "PASS", g_failures);
    return g_failures ? 1 : 0;
}

constexpr const char* kUsage =
    "usage: echo_ops --project <file.emk2> --ops <ops.jsonl> --corpus <dir> --roster <level_roster.tsv>\n"
    "                [--save | --save-as <file.emk2>] [--export <dir> --no-bake --install <game folder> [--map <name>] [--quest <Quest packages>]]\n"
    "       echo_ops --new <blank:<template>|level:<stock level>> --name <map> --save-as <file.emk2> --ops ... --corpus ... --roster ...\n"
    "       echo_ops --selftest <corpus> <scratch> <roster> [--mutant no-dispatch|map-keeps-keys|bare-literal|bare-mints-again]\n";

}  // namespace

int main(int argc, char** argv) {
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 2;
    std::vector<std::string> args(argv + 1, argv + argc);
    if (!args.empty() && args[0] == "--selftest") {
        const std::string mutant = args.size() == 6 && args[4] == "--mutant" ? args[5] : std::string();
        if (mutant == "no-dispatch") g_mutant_no_dispatch = true;
        else if (mutant == "map-keeps-keys") g_mutant_map_keeps_keys = true;
        else if (mutant == "bare-literal") agent::g_mutant_bare_event_unscoped = true;
        else if (mutant == "bare-mints-again") ui::gamemode::detail::set_build_mutant(ui::gamemode::detail::BuildMutant::BareEventMintsAgain);
        else if (args.size() != 4) {
            std::fprintf(stderr, "%s", kUsage);
            return 2;
        }
        return selftest({args[1], args[3], {}}, args[2]);
    }
    Job  job;
    bool no_bake = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& flag  = args[i];
        const bool         value = i + 1 < args.size();
        if (flag == "--save") job.save = true;
        else if (flag == "--no-bake") no_bake = true;
        else if (flag == "--project" && value) job.project = args[++i];
        else if (flag == "--new" && value) job.start = args[++i];
        else if (flag == "--name" && value) job.name = args[++i];
        else if (flag == "--ops" && value) job.ops = args[++i];
        else if (flag == "--corpus" && value) job.src.corpus = args[++i];
        else if (flag == "--roster" && value) job.src.roster = args[++i];
        else if (flag == "--install" && value) job.src.install = args[++i];
        else if (flag == "--save-as" && value) job.save_as = args[++i];
        else if (flag == "--export" && value) job.export_dir = args[++i];
        else if (flag == "--quest" && value) job.quest_data = args[++i];
        else if (flag == "--map" && value) job.map = args[++i];
        else {
            std::fprintf(stderr, "%s", kUsage);
            return 2;
        }
    }
    const bool source_given = job.start.empty() ? !job.project.empty() : job.project.empty() && !job.name.empty() && !job.save_as.empty();
    if (!source_given || job.ops.empty() || job.src.corpus.empty() || job.src.roster.empty() ||
        (!job.export_dir.empty() && (!no_bake || job.src.install.empty()))) {
        std::fprintf(stderr, "%s--export needs --no-bake (echo_ops has no GPU to bake with) and --install\n", kUsage);
        return 2;
    }
    return run_job(job);
}

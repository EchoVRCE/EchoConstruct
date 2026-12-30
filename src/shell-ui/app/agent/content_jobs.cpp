// MCP A6: ec_job's jobs. Export to the project and the approved installs are the Play panel's own PlayJob (its export
// runs on a worker); a model import reads the file on a worker and places it on the main thread; a bake is the
// editor's own bake. The job table lives on the main thread: every call reaches it through Bridge::on_main, and the
// network thread never waits for it.

#include <algorithm>
#include <future>
#include <thread>
#include <ui/app_jobs.hpp>
#include <ui/stock_scripts.hpp>
#include <ui/game_names.hpp>
#include <ui/id_name_snapshot.hpp>
#include <map>
#include <mutex>
#include <regex>
#include <set>

#include <echo/assembler/script_stage.hpp>
#include <echo/bakes/probe_set.hpp>
#include <echo/codecs/collision_hull.hpp>
#include <echo/distribution/identities.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/importers/model_import.hpp>
#include <echo/persistence/project.hpp>
#include <ui/finding_text.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/generated_content.hpp>
#include <ui/map_builder.hpp>
#include <ui/probe_fit.hpp>
#include <ui/project_assets.hpp>
#include <ui/reimport_job.hpp>
#include <ui/stock_scripts.hpp>
#include <ui/user_templates.hpp>
#include <ui/vis_check.hpp>
#include <ui/vis_rooms.hpp>

#include "content.hpp"
#include "material_editor_jobs.hpp"
#include "op_registry.hpp"
#include "script_graphs.hpp"
#include "texture_files.hpp"
#include <echo/quest/quest_pack_writer.hpp>
#include <ui/headset_export.hpp>
#include <ui/quest_report_view.hpp>

#include "user_intent.hpp"
#include "json_util.hpp"
#include "vis_handles.hpp"

namespace echo::agent {
namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

constexpr auto kMainTimeout = 30s;

struct Job {
    u32                                              id{};
    std::string                                      session, kind;
    std::unique_ptr<ui::PlayJob>                     play;
    std::shared_ptr<ui::ServerFileJob>               server;   // the export's file for game servers, while it is being made
    std::optional<ui::JobRequest>                    waiting;         // a play or export that cannot start yet
    u64                                              waiting_map{};   // the session's generation when it was asked for
    std::future<Result<importers::ImportedModel>>    import;
    std::string                                      import_name;
    importers::ModelImportOptions                    import_options;
    Vec3                                             import_at{};
    bool                                             import_keeps_positions = false;
    codecs::CollisionShape                           import_shape{codecs::CollisionShape::Simplified};
    bool                                             bake{};
    std::future<Result<Json>>                        work;   // a worker job's whole result (texture_prepare)
    std::optional<ui::ReimportJob>                   reimport;
    std::future<Result<bakes::ProbeSet>>             probe_fit;
    std::pair<u64, std::size_t>                      fit_against{};   // layout_revision when the fit started
    std::shared_ptr<ui::VisCheckRun>                 vis;    // vis_check
    std::shared_ptr<ui::VisRoomsRun>                 rooms;  // vis_suggest
    u64                                              lighting_serial{};   // lighting_fit: the LightingFitOutcome serial of its solve
    std::string                                      state{"running"};   // running | done | failed | cancelled
    std::vector<std::string>                         log;
    Json                                             warnings = Json::array();   // every warning the user is shown for this job
    Json                                             result = Json::object();
    Json                                             script_trace = Json::array();   // play: the game log's script lines
    u64                                              script_errors{};
};

constexpr std::size_t kScriptTraceKept = 400;   // the trace keeps the first lines; script_errors counts them all
constexpr std::size_t kWaitLogKept     = 40;    // a wait reply's log tail; ec_job log reads the rest

// Main thread only.
std::map<u32, Job> g_jobs;
u32                g_next_job = 1;

// Any thread: install requests waiting for the user, and the jobs approved ones started.
std::mutex                      g_ticket_mutex;
std::map<u32, InstallRequest>   g_pending_installs;
std::map<u32, u32>              g_ticket_jobs;

std::string job_id(u32 id) { return "j:" + std::to_string(id); }

std::optional<u32> parse_job(const Json& v) {
    const std::string& s = v.as_string();
    if (!s.starts_with("j:")) return std::nullopt;
    try {
        return static_cast<u32>(std::stoul(s.substr(2)));
    } catch (...) {
        return std::nullopt;
    }
}

Result<std::string> job_failed(std::string code, std::string message) {
    return Result<std::string>(std::vector<Diagnostic>{agent_error(std::move(code), std::move(message))});
}

std::string folded_path(const fs::path& p) {
    std::wstring w = p.lexically_normal().wstring();
    for (wchar_t& c : w) c = static_cast<wchar_t>(towlower(c));
    while (!w.empty() && (w.back() == L'\\' || w.back() == L'/')) w.pop_back();
    return echo::path_utf8(fs::path(w));
}

bool inside(const fs::path& path, const fs::path& root) {
    if (root.empty()) return false;
    std::error_code ec;
    const std::string p = folded_path(fs::weakly_canonical(path, ec)), r = folded_path(fs::weakly_canonical(root, ec));
    return p == r || (p.size() > r.size() && p.starts_with(r) && (p[r.size()] == '\\' || p[r.size()] == '/'));
}

Job& new_job(std::string session, std::string kind) {
    const u32 id = g_next_job++;
    Job& job     = g_jobs[id];
    job.id       = id;
    job.session  = std::move(session);
    job.kind     = std::move(kind);
    return job;
}

std::string job_waits_for() {
    const ContentServices& services = content_services();
    return services.job_waits_for ? services.job_waits_for() : std::string();
}

ui::JobRequest job_request(const ui::EditorController& c, ui::JobKind kind, const std::string& map) {
    const ContentServices& services = content_services();
    ui::JobRequest request;
    request.kind                    = kind;
    request.export_options.map_name = map;
    request.install_root            = services.install_root ? services.install_root() : fs::path{};
    request.maps_root               = services.maps_root ? services.maps_root() : fs::path{};
    const model::mode::ModeSpec mode = c.mode();
    // As the Play panel does (rules_gametype): the chosen family, else the level's kind, under any stored gametype.
    request.gametype = mode.gametypes.empty() ? dist::effective_gametype(c.play_preset().gametype, c.session().gametype())
                                              : mode.gametypes.front();
    return request;
}

constexpr const char* kMapNameRule = "The map name is up to 63 lowercase letters, digits or underscores and starts with a letter";

Result<fs::path> project_output(const std::string& map) {
    if (!kfclvl::is_valid_map_name(map)) return Result<fs::path>(std::vector<Diagnostic>{agent_error("E_ARGS", kMapNameRule)});
    const ContentServices& services = content_services();
    const fs::path folder = services.project_folder ? services.project_folder() : fs::path{};
    if (folder.empty()) return Result<fs::path>(std::vector<Diagnostic>{agent_error("E_UNAVAILABLE", "Export to the project needs a saved project; ask the user to save it first")});
    if (inside(folder, services.install_root ? services.install_root() : fs::path{})) {
        return Result<fs::path>(std::vector<Diagnostic>{agent_error("E_PATH", "The project's export folder is inside the game folder; export refuses to write there")});
    }
    return folder / (map + ".kfclvl");
}

// A job's log words each finding as the Issues panel does: one table for both.
std::string log_line(const ui::Issue& issue) {
    return g_mutant_raw_finding_text ? issue.code + ": " + issue.message : ui::finding_line(issue);
}

std::string log_line(const Diagnostic& d) { return log_line(ui::Issue{d.severity, d.code, d.message}); }

void start_play(ui::EditorController& c, Job& job, ui::JobRequest request) {
    if (const std::string first = job_waits_for(); !first.empty()) {
        job.log.push_back("Waiting for " + first + "; it starts when that is done.");
        job.waiting     = std::move(request);
        job.waiting_map = c.session().generation();
        return;
    }
    const ContentServices& services = content_services();
    Status                 refused;
    job.play = services.start_job ? services.start_job(c, std::move(request), refused)
                                  : ui::start_play_job(c, std::move(request), std::make_shared<ui::PlayMonitor>(), refused);
    if (job.play) return;
    job.state = "failed";
    for (const Diagnostic& d : refused.diagnostics()) job.log.push_back(log_line(d));
}

void advance_waiting(ui::EditorController& c, Job& job) {
    if (job.waiting_map != c.session().generation()) {
        job.state = "cancelled";
        job.log.push_back("Another map was opened first, so nothing was started.");
    } else if (job_waits_for().empty()) {
        ui::JobRequest request = std::move(*job.waiting);
        job.waiting.reset();
        start_play(c, job, std::move(request));
    }
}

// The Play panel's stock-replacement sentence: the job goes ahead, and its log and the reply carry it.
std::string stock_replacement_notice(const ui::EditorController& c, ui::JobKind kind, const std::string& map) {
    if (g_mutant_stock_notice_silent) return {};
    Result<ui::ExportTarget> target =
        ui::export_target(c.session().settings(), map, [&c](std::string_view name) { return c.session().is_stock_name(name); });
    return target.has_value() ? ui::stock_replacement_message(target.value(), kind == ui::JobKind::Play) : std::string();
}

// The Export question's Save as a copy: a map over a stock level takes a name of its own, one
// undoable Level name edit; the user saves the project, as every agent edit waits for the user's Save. Empty: `map`
// replaces no stock level, so nothing is renamed.
Result<std::string> rename_stock_copy(ui::EditorController& c, const std::string& map) {
    const ui::StockNameTest is_stock = [&c](std::string_view name) { return c.session().is_stock_name(name); };
    const Result<ui::ExportTarget> target = ui::export_target(c.session().settings(), map, is_stock);
    if (!target.has_value() || !target.value().replaces) return std::string();
    const std::string copy = g_mutant_stock_copy_keeps_name ? map : ui::stock_copy_name(c.session().settings(), target.value(), is_stock);
    if (copy.empty()) {
        return job_failed("E_ARGS", map + " is written under the stock level " + *target.value().replaces
                                        + " it replaces inside its host, so it has no copy; leave out `stock`");
    }
    if (g_mutant_stock_copy_unmoved) {
        c.session().set_map_name(copy);
    } else if (const Status renamed = ui::gamemode::rename_map(c, copy); !renamed.ok()) {
        return Result<std::string>(std::vector<Diagnostic>(renamed.diagnostics().begin(), renamed.diagnostics().end()));
    }
    return copy;
}

Json stock_replacement_warning(const std::string& notice) {
    Json warning = Json::object();
    warning.set("code", std::string(dist::export_codes::kReplacesStock));
    warning.set("message", notice + " Tell the user which stock level this replaces.");
    return warning;
}

// The project-derived fields as the agent set them before the shared builder; only the agent-own-quest-fields mutant.
void set_quest_fields_v2(ui::JobRequest& request, const persist::ProjectSettings& project, const fs::path& quest_data) {
    request.targets = project.export_targets.value_or(persist::ExportTargets{});
    request.quest_data = quest_data;
    request.quest_headset_test_pack = request.targets.quest && project.quest_export && project.quest_export->headset_test_pack;
    if (request.quest_headset_test_pack) request.quest_replace_level = project.quest_export->headset_level;
    request.quest_replace_acknowledged = request.quest_replace_level.has_value();
}

}  // namespace

Result<ui::JobRequest> export_request(const ui::EditorController& c, const fs::path& output, const std::string& map) {
    ui::JobRequest request         = job_request(c, ui::JobKind::Export, map);
    request.export_options.output  = output;
    request.project                = ui::map_identity(c.session());
    request.export_options.force_replace_stock = !stock_replacement_notice(c, ui::JobKind::Export, map).empty();
    const ContentServices& services = content_services();
    const fs::path quest_data = services.quest_data ? services.quest_data() : fs::path{};
    if (perf::mutant("agent-own-quest-fields")) {
        set_quest_fields_v2(request, c.session().settings(), quest_data);
        return request;
    }
    if (Status project = ui::apply_project_export_settings(request, c.session().settings(), map, quest_data); !project.ok())
        return std::vector<Diagnostic>(project.diagnostics().begin(), project.diagnostics().end());
    ui::choose_headset_level(request, c, map);
    return request;
}

namespace {

void start_export(ui::EditorController& c, Job& job, const fs::path& output, const std::string& map, bool into_game) {
    Result<ui::JobRequest> built = export_request(c, output, map);
    if (!built.has_value()) {
        job.state = "failed";
        for (const Diagnostic& d : built.diagnostics()) job.log.push_back(log_line(d));
        return;
    }
    ui::JobRequest& request = built.value();
    if (const std::string stock = stock_replacement_notice(c, ui::JobKind::Export, map); !stock.empty()) {
        job.log.push_back(stock);
        job.warnings.push(stock_replacement_warning(stock));
    }
    // As with a PC stock level the agent's log carries the sentence, so the user is told before the headset changes.
    if (request.quest_replace_level)
        job.log.push_back("QUEST.EXPORT.REPLACES_STOCK: " + quest::quest_stock_replacement_message(*request.quest_replace_level, 0));
    // The job's default copies the file into nevr's maps folder; export to the project never does.
    if (!into_game && !g_mutant_export_into_game) request.copy_into_game = false;
    start_play(c, job, std::move(request));
}

void place_import(ui::EditorController& c, Job& job, const importers::ImportedModel& model) {
    ui::Transform where;
    const Aabb& rest = model.drop_bounds;
    if (!job.import_keeps_positions) where.pos = {job.import_at.x - (rest.lo.x + rest.hi.x) * 0.5f, job.import_at.y - rest.lo.y, job.import_at.z - (rest.lo.z + rest.hi.z) * 0.5f};
    const std::size_t before = c.document().actors.size(), lights_before = c.document().lights.size();
    const Status status = c.place_imported_model(job.import_name, model.parts, model.part_bounds, where,
                                                 {model.textures, model.materials, model.part_submesh_materials},
                                                 ui::ImportOrigin{job.import_options.file, job.import_options.scale, job.import_options.up,
                                                                  ui::stamp_source(job.import_options.file).value_or(ui::SourceStamp{}), std::nullopt,
                                                                  job.import_options.separate_objects, job.import_options.keep_lods},
                                                 model.lights,
                                                 false, job.import_shape, ui::EditorController::imported_layout(model));
    for (const Diagnostic& d : status.diagnostics()) job.log.push_back(log_line(d));
    if (!status.ok()) {
        job.state = "failed";
        return;
    }
    Json added = Json::array();
    for (std::size_t i = before; i < c.document().actors.size(); ++i) added.push(handle_of(c.document().actors[i]));
    job.result.set("model", job.import_name);
    job.result.set("added", std::move(added));
    Json lights = Json::array();
    for (std::size_t i = lights_before; i < c.document().lights.size(); ++i) lights.push(light_handle(c.document().lights[i].id));
    if (lights.size() != 0) job.result.set("lights", std::move(lights));
    for (const std::string& note : model.light_notes) job.log.push_back(note);
    job.state = "done";
}

// The Assets panel's re-import steps, worded as its log words them.
void advance_reimport(ui::EditorController& c, Job& job) {
    using Step = ui::ReimportJob::Step;
    ui::ReimportJob& reimport = *job.reimport;
    const Step       step     = reimport.poll(c);
    if (step == Step::Reading || step == Step::Unwrapping) return;
    for (const Diagnostic& d : reimport.status().diagnostics()) job.log.push_back(log_line(d));
    job.result.set("model", reimport.name());
    job.state = "failed";
    switch (step) {
        case Step::Applied:
            job.result.set("reimported", true);
            job.state = "done";
            break;
        case Step::Unchanged:
            job.result.set("reimported", false);
            job.log.push_back(path_utf8(reimport.origin().file.filename()) + " has the content last imported; " + reimport.name() + " is up to date.");
            job.state = "done";
            break;
        case Step::Stale: job.log.push_back("The level or project closed while the file loaded; nothing was re-imported."); break;
        case Step::Unreadable: job.log.push_back("Could not read " + path_utf8(reimport.origin().file) + "; " + reimport.name() + " was not re-imported."); break;
        default: job.log.push_back(reimport.name() + " was not re-imported; its placements are unchanged."); break;
    }
}

// What a probe fit was computed against: a fit over an older layout is not applied (Fit reflection probes does the same).
std::pair<u64, std::size_t> layout_revision(ui::EditorController& c) { return {c.document_generation(), c.session().commands().undo_depth()}; }

void apply_probe_fit(ui::EditorController& c, Job& job, const Result<bakes::ProbeSet>& fitted) {
    job.state = "failed";
    if (!fitted.ok()) {
        for (const Diagnostic& d : fitted.diagnostics()) job.log.push_back(log_line(d));
        return;
    }
    if (layout_revision(c) != job.fit_against) {
        job.log.push_back("The layout changed while reflection probes were being fitted, so none were placed. Fit again.");
        return;
    }
    const Status applied = c.set_reflection_probes(fitted.value());
    for (const Diagnostic& d : applied.diagnostics()) job.log.push_back(log_line(d));
    if (!applied.ok()) return;
    job.result.set("probes", static_cast<u64>(fitted.value().probes.size()));
    job.state = "done";
}

Json vis_rooms_json(const VisRoomsReport& report) {
    const auto rows = [](const std::vector<VisZonePair>& pairs) {
        Json out = Json::array();
        for (const VisZonePair& p : pairs) {
            Json row = Json::array();
            row.push(id_json(vis_zone_handle(p.a)));
            row.push(id_json(vis_zone_handle(p.b)));
            out.push(std::move(row));
        }
        return out;
    };
    Json out = Json::object();
    out.set("hideable", rows(report.hideable));
    out.set("open", rows(report.open));
    if (!report.note.empty()) out.set("note", report.note);
    return out;
}

// vis_check's result: the shipped kind, the timing and every finding with its fix id and witness.
Json vis_check_json(const VisCheckReport& report) {
    Json out = Json::object();
    out.set("shipped", std::string(report.kind == VisShipKind::Built ? "built" : report.kind == VisShipKind::AllVisible ? "all_visible" : "stock"));
    if (!report.why.empty()) out.set("why", report.why);
    out.set("ms", report.ms);
    out.set("plan_ms", report.plan_ms);
    out.set("triangles", static_cast<u64>(report.triangles));
    out.set("segments", report.segments);
    Json rows = Json::array();
    for (const VisShipFinding& f : report.findings) {
        Json row = Json::object();
        row.set("code", f.code);
        row.set("message", f.text);
        row.set("suggestion", f.suggestion);
        if (!f.fix.empty()) row.set("fix", f.fix);
        Json zones = Json::array();
        for (u64 z : f.zones) zones.push(z);
        row.set("zones", std::move(zones));
        Json actors = Json::array();
        for (ActorNameHash a : f.actors) actors.push(static_cast<u64>(a));
        row.set("actors", std::move(actors));
        if (!f.details.empty()) row.set("witness", f.details.front());
        rows.push(std::move(row));
    }
    out.set("findings", std::move(rows));
    return out;
}

// Main thread: moves a job on from what its worker produced.
// A lighting_fit job follows the editor's one solve by the serial its start returned.
void advance_lighting_fit(Job& job) {
    const ContentServices& services = content_services();
    if (!services.lighting_fit_outcome) {
        job.log.push_back("This editor no longer reports its lighting solve");
        job.state = "failed";
        return;
    }
    const LightingFitOutcome outcome = services.lighting_fit_outcome();
    using State = LightingFitOutcome::State;
    if (outcome.serial == job.lighting_serial && outcome.state == State::Running) return;
    if (outcome.serial != job.lighting_serial) {
        job.log.push_back("This solve ended before its result was read and a later Solve lighting (slow) started; the level's lighting notice says where it stands");
        job.state = "failed";
        return;
    }
    if (!outcome.message.empty()) job.log.push_back(outcome.message);
    job.state = outcome.state == State::Applied ? "done" : outcome.state == State::Cancelled ? "cancelled" : "failed";
}

// Rule W (FW-HEXFIX 2.1): a job's worker names ids through the document and game names taken here, at launch, on the
// main thread.
foundation::IdNamerSources launch_names(const ui::EditorController& c) {
    return {ui::snapshot_id_names(c.document(), c.session().names()), ui::game_name_source(c.session().names_shared())};
}

void advance(ui::EditorController& c, Job& job) {
    if (job.state != "running") return;
    if (job.waiting) advance_waiting(c, job);
    if (job.play) {
        const ui::JobUpdate update = job.play->poll();
        if (update.quest_report)
            ui::publish_quest_report(update.quest_report, ui::QuestReportKind::Export, job.play->map_name(), update.quest.path);
        if (update.quest.status != ui::TargetStatus::NotAsked) {
            const ui::TargetResult& q = update.quest;
            const bool written = q.status == ui::TargetStatus::Written;
            Json quest = Json::object();
            quest.set("status", written ? "written" : q.status == ui::TargetStatus::Cancelled ? "cancelled" : "failed");
            if (!q.why.empty()) quest.set("why", without_folders(q.why));
            quest.set("map", written ? Json(path_utf8(q.path)) : Json());
            quest.set("pack", q.pack.empty() ? Json() : Json(path_utf8(q.pack)));
            quest.set("report", written ? Json(path_utf8(q.path.parent_path() / "quest_report.json")) : Json());
            quest.set("ledger", written ? Json(path_utf8(q.path.parent_path() / "quest_ledger.tsv")) : Json());
            Json counts = Json::object();
            counts.set("converted", static_cast<double>(q.converted));
            counts.set("dropped", static_cast<double>(q.dropped));
            counts.set("unverified", static_cast<double>(q.unverified));
            counts.set("overrides", static_cast<double>(q.overrides));
            quest.set("counts", std::move(counts));
            job.result.set("quest", std::move(quest));
        }
        if (update.server) job.server = update.server;
        if (job.server && job.play->cancelling()) job.server->cancel();
        if (const ui::ServerFile* file = job.server ? job.server->file() : nullptr) {
            Json server = Json::object();
            server.set("file", file->path.empty() ? Json() : Json(path_utf8(file->path)));
            if (!file->why.empty()) server.set("why", file->why);
            Json notes = Json::array();
            for (const ui::ServerFileNote& note : file->notes) {
                Json row = Json::object();
                row.set("text", ui::server_note_text(c.document(), note));
                if (!note.graph.empty()) row.set("graph", note.graph);
                if (note.node != 0) row.set("node", static_cast<double>(note.node));
                row.set("objects", static_cast<double>(note.objects.size()));
                notes.push(std::move(row));
            }
            server.set("notes", std::move(notes));
            job.result.set("server", std::move(server));
            job.server.reset();
        }
        for (const ui::JobLine& line : update.lines) {
            job.log.push_back(std::string(line.source) + ": " + line.text);
            if (line.source != ui::kScriptTraceSource) continue;
            const std::string_view kind = dist::script_trace_kind(line.text);
            if (kind == "error") ++job.script_errors;
            if (job.script_trace.size() >= kScriptTraceKept) continue;
            Json row = Json::object();
            row.set("kind", std::string(kind));
            row.set("line", line.text);
            job.script_trace.push(std::move(row));
        }
        for (const ui::Issue& issue : update.issues) {
            job.log.push_back(log_line(issue));
            if (issue.severity != Severity::Warning) continue;
            Json warning = Json::object();
            warning.set("code", issue.code);
            warning.set("message", log_line(issue));
            job.warnings.push(std::move(warning));
        }
        if (!job.play->done() || job.server) return;
        const ui::JobStage stage = job.play->stage();
        job.state = stage == ui::JobStage::Finished ? "done" : stage == ui::JobStage::Cancelled ? "cancelled" : "failed";
        if (const std::optional<fs::path> out = job.play->output()) job.result.set("file", echo::path_utf8(out->filename()));
        if (const std::optional<ui::StagedLaunch> staged = job.play->staged()) job.result.set("staged", ui::staged_command_line(*staged));
        if (stage == ui::JobStage::Finished) job.result.set("unchecked", unchecked_rows(job.play->unchecked()));
        // No bake could run, so the map shipped simpler lighting: the agent sees why and the action that lights it fully.
        if (const std::string fallback = job.play->lighting_fallback(); !fallback.empty()) {
            Json row = Json::object();
            row.set("message", fallback);
            row.set("action", std::string("job:bake_final"));
            job.result.set("lighting_fallback", std::move(row));
        }
    } else if (job.import.valid()) {
        if (job.import.wait_for(0s) != std::future_status::ready) return;
        Result<importers::ImportedModel> model = job.import.get();
        foundation::fill_names(model);
        if (!model.ok()) {
            for (const Diagnostic& d : model.diagnostics()) job.log.push_back(log_line(d));
            job.state = "failed";
            return;
        }
        place_import(c, job, model.value());
    } else if (job.reimport) {
        advance_reimport(c, job);
    } else if (job.probe_fit.valid()) {
        if (job.probe_fit.wait_for(0s) != std::future_status::ready) return;
        Result<bakes::ProbeSet> fit = job.probe_fit.get();
        foundation::fill_names(fit);
        apply_probe_fit(c, job, std::move(fit));
    } else if (job.bake) {
        const ContentServices& services = content_services();
        if (!services.bake_running || !services.bake_running()) job.state = "done";
    } else if (job.work.valid()) {
        if (job.work.wait_for(0s) != std::future_status::ready) return;
        Result<Json> done = job.work.get();
        foundation::fill_names(done);
        if (!done.ok()) {
            for (const Diagnostic& d : done.diagnostics()) job.log.push_back(log_line(d));
            job.state = "failed";
            return;
        }
        job.result = std::move(done.value());
        job.state  = "done";
    } else if (job.vis) {
        if (job.vis->report.wait_for(0s) != std::future_status::ready) return;
        const Result<VisCheckReport> report = job.vis->report.get();
        if (!report.ok()) {
            for (const Diagnostic& d : report.diagnostics()) job.log.push_back(log_line(d));
            job.state = job.vis->cancel ? "cancelled" : "failed";
            return;
        }
        job.result = vis_check_json(report.value());
        job.state  = "done";
    } else if (job.rooms) {
        if (job.rooms->report.wait_for(0s) != std::future_status::ready) return;
        const Result<VisRoomsReport> report = job.rooms->report.get();
        if (job.rooms->cancel || !report.ok()) {
            for (const Diagnostic& d : report.diagnostics()) job.log.push_back(log_line(d));
            job.state = job.rooms->cancel ? "cancelled" : "failed";
            return;
        }
        job.result = vis_rooms_json(report.value());
        job.state  = "done";
    } else if (job.lighting_serial != 0) {
        advance_lighting_fit(job);
    }
}

// Coarse percent for progress notifications: a Play/Export job by stage, a bake by the bake's own fraction.
double job_pct(const Job& job) {
    if (job.state != "running") return 100;
    if (job.play) {
        switch (job.play->stage()) {
            case ui::JobStage::BakingPreview:
            case ui::JobStage::BakingFinal: return 10;
            case ui::JobStage::Exporting:   return 40;
            case ui::JobStage::Installing:  return 75;
            case ui::JobStage::Launching:   return 85;
            case ui::JobStage::Loading:     return 90;
            case ui::JobStage::InGame:      return 95;
            default:                        return 99;
        }
    }
    if (job.vis) return std::clamp(job.vis->progress.load() * 100.0, 0.0, 99.0);
    if (job.bake) {
        const ContentServices& services = content_services();
        return services.bake_progress ? std::clamp(services.bake_progress() * 100.0, 0.0, 99.0) : 0;
    }
    return 0;
}

// What an export is at: "Quest: script 3 of 12". Empty in every other stage.
std::string export_step(const Job& job) {
    if (job.state != "running" || !job.play || job.play->stage() != ui::JobStage::Exporting) return {};
    const ui::PlayJob::Step step = job.play->step();
    const std::string       text = step.text.empty() ? "Making the map file" : step.text;
    return step.share < 0.f ? text : text + ", " + std::to_string(static_cast<int>(step.share * 100.f)) + (job.server ? "%" : "% of the pictures");
}

Json job_json(const Job& job, bool with_log, std::size_t since) {
    Json out = Json::object();
    out.set("ok", true);
    out.set("job", job_id(job.id));
    out.set("kind", job.kind);
    out.set("state", job.state);
    const std::string step = export_step(job);
    if (job.state == "running" && step.empty()) out.set("pct", static_cast<u64>(job_pct(job)));   // an export's steps have no common measure
    if (job.play && job.state == "running") {
        std::string stage(ui::stage_name(job.play->stage()));
        if (!step.empty()) stage += ", " + step;
        out.set("stage", std::move(stage));
        if (const std::string who = job.play->gpu_wait(); !who.empty()) out.set("gpu_wait", who);
        if (job.play->can_play_without_bake()) out.set("can_play_without_bake", true);
    }
    if (job.waiting && job.state == "running") out.set("waiting_for", job_waits_for());
    if (job.play) {
        Json trace = Json::object();
        trace.set("errors", job.script_errors);
        trace.set("lines", job.script_trace);
        if (job.script_trace.size() >= kScriptTraceKept) trace.set("truncated", true);
        out.set("script_trace", std::move(trace));
    }
    if (job.state == "done") out.set("result", job.result);
    if (job.state == "failed" && !job.log.empty()) out.set("error", job.log.back());
    if (with_log) {
        Json lines = Json::array();
        for (std::size_t i = since; i < job.log.size(); ++i) lines.push(job.log[i]);
        out.set("lines", std::move(lines));
        out.set("next", static_cast<u64>(job.log.size()));
    }
    return out;
}

// AI parity: the wait reply carries what the Play panel shows the user, every warning and the end of the log.
Json wait_json(const Job& job) {
    Json out = job_json(job, false, 0);
    if (g_mutant_wait_hides_log) return out;
    out.set("warnings", job.warnings);
    Json tail = Json::array();
    for (std::size_t i = job.log.size() > kWaitLogKept ? job.log.size() - kWaitLogKept : 0; i < job.log.size(); ++i) tail.push(job.log[i]);
    out.set("log", std::move(tail));
    out.set("log_total", static_cast<u64>(job.log.size()));
    return out;
}

constexpr std::string_view kJobKinds[] = {"export",          "bake_preview",   "bake_final",      "import_model", "model_reimport",
                                          "probe_fit",       "lighting_fit",    "texture_prepare", "texture_recipe", "material_import", "vis_check", "vis_suggest",
                                          "play",            "play_stage_only", "export_into_game",
                                          "open_project",    "new_project",     "save_template"};

std::string job_kind_list() {
    std::string list;
    for (std::size_t i = 0; i < std::size(kJobKinds); ++i) list += std::string(i == 0 ? "" : i + 1 == std::size(kJobKinds) ? " or " : ", ") + std::string(kJobKinds[i]);
    return list;
}

Result<std::string> start_job(Bridge&, ui::EditorController& c, const std::string& session, const Json& args) {
    const std::string& kind = args["kind"].as_string();
    if (kind == "lighting_fit") {
        // The one agent mint: this body runs inside Bridge::pump on the main thread, so the intent is this frame's.
        // The menu's own rule refuses it (no level, a solve or bake running, nothing to solve) with the menu's words.
        const ContentServices& services = content_services();
        if (!services.start_lighting_fit || !services.lighting_fit_outcome)
            return job_failed("E_UNAVAILABLE", "This editor cannot solve lighting for the assistant");
        if (std::string why = services.start_lighting_fit(agent_intent_for_request()); !why.empty())
            return job_failed("E_LIGHTING_SOLVE_BLOCKED", why);
        Job& job = new_job(session, kind);
        job.lighting_serial = services.lighting_fit_outcome().serial;
        return job_json(job, false, 0).dump();
    }
    if (!c.session().is_open()) return job_failed("E_NO_LEVEL", "No level is open");
    if (kind == "export") {
        std::string map = args["map"].is_string() ? args["map"].as_string() : script_map_name(c);
        const std::string stock_choice = args["stock"].is_string() ? args["stock"].as_string() : "replace";
        if (stock_choice != "replace" && stock_choice != "copy") {
            return job_failed("E_ARGS", "`stock` is \"replace\" (the default: the export replaces a stock level of its name) or \"copy\"");
        }
        Result<fs::path> output = project_output(map);
        if (!output.ok()) return Result<std::string>(std::vector<Diagnostic>(output.diagnostics().begin(), output.diagnostics().end()));
        // The Export button's gate: a Blocking finding refuses before anything is built or baked.
        std::vector<Diagnostic> blockers;
        for (const ui::PreflightFinding& f : preflight_findings(c, ui::PreflightIntent::Export)) {
            if (!ui::blocks(f) || g_mutant_export_ungated) continue;
            ui::Issue issue{f.severity, f.code, f.message};
            issue.details = f.details;
            blockers.push_back(Diagnostic{Severity::Blocking, f.code, log_line(issue), {}, {}});
        }
        if (!blockers.empty()) return Result<std::string>(std::move(blockers));
        std::string copy_of;
        if (stock_choice == "copy") {
            const Result<std::string> copy = rename_stock_copy(c, map);
            if (!copy.ok()) return copy;
            if (!copy.value().empty()) {
                copy_of = std::exchange(map, copy.value());
                output  = project_output(map);
                if (!output.ok()) return Result<std::string>(std::vector<Diagnostic>(output.diagnostics().begin(), output.diagnostics().end()));
            }
        }
        // The build refuses the same, but only after the lighting.
        if (map != script_map_name(c) && !verify_script_map_name(c.document(), c.session().graphs().get(), map, ui::is_game_script).ok()) {
            return job_failed("SCR.STAGE.MAP_RENAMED", "The scripts of this map belong to its name, " + script_map_name(c) + ", and would not run in " + map
                                                           + R"(. {"op":"level.set","fields":{"map_name":")" + map
                                                           + R"("}} renames the map with its scripts; then export without `map`)");
        }
        const std::vector<UncheckedPart> unchecked = unchecked_for(c, map);
        Job& job = new_job(session, kind);
        start_export(c, job, output.value(), map, false);
        Json warnings = unchecked_warnings(unchecked);
        for (const Json& w : job.warnings.items()) warnings.push(w);
        job.warnings = warnings;
        Json out = job_json(job, false, 0);
        if (!copy_of.empty()) {
            out.set("map", map);
            out.set("copy_of", copy_of);
            out.set("note", "The Level name is now " + map + ", so this export leaves the stock level " + copy_of
                                + " as it is. Tell the user to save the project.");
        }
        out.set("warnings", std::move(warnings));
        return out.dump();
    }
    if (kind == "bake_preview" || kind == "bake_final") {
        const ContentServices& services = content_services();
        if (!services.request_bake) return job_failed("E_UNAVAILABLE", "This editor cannot bake (no DXR-capable GPU, or no bake service)");
        if (services.bake_running && services.bake_running()) return job_failed("E_JOB_RUNNING", "A bake is already running; poll it or wait");
        const std::string only = args["only"].is_string() ? args["only"].as_string() : std::string();
        if (!only.empty() && (kind != "bake_final" || (only != "selected" && only != "new" && only != "out_of_date")))
            return job_failed("E_ARGS", "only is selected, new or out_of_date, on a bake_final job (the Lighting options' \"... objects only\" bakes)");
        if (!only.empty() && !services.request_rebake) return job_failed("E_UNAVAILABLE", "This editor cannot run a scoped bake");
        bakes::FinalQualitySetting quality = c.session().bake_quality();
        if (const Json& word = args["quality"]; !word.is_null()) {
            static const std::map<std::string, bakes::FinalLevel> levels{{"draft", bakes::FinalLevel::Draft}, {"normal", bakes::FinalLevel::Normal},
                                                                         {"high", bakes::FinalLevel::High}, {"ultra", bakes::FinalLevel::Ultra}};
            const auto level = word.is_string() ? levels.find(word.as_string()) : levels.end();
            if (kind != "bake_final" || level == levels.end()) return job_failed("E_ARGS", "quality is draft, normal, high or ultra, on a bake_final job");
            if (level->second != quality.level) {
                const Status may = user_says_yes("bake_final", "Let the assistant change this map's lighting quality to " + word.as_string() + " and finish the lighting?", {}, false);
                if (!may.ok()) return job_failed(may.diagnostics().front().code, may.diagnostics().front().message);
            }
            quality.level = level->second;
        }
        if (args["volume_lights"].is_bool()) quality.volume_lights = args["volume_lights"].as_bool();
        if (quality != c.session().bake_quality()) c.session().set_bake_quality(quality);
        const Status started = only.empty() ? services.request_bake(kind == "bake_final") : services.request_rebake(only);
        if (!started.ok()) return Result<std::string>(std::vector<Diagnostic>(started.diagnostics().begin(), started.diagnostics().end()));
        Job& job = new_job(session, kind);
        job.bake = true;
        return job_json(job, false, 0).dump();
    }
    if (kind == "import_model") {
        const ContentServices& services = content_services();
        const Result<fs::path> file = checked_input_file(args["file"].as_string(), services.install_root ? services.install_root() : fs::path{});
        if (!file.ok()) return Result<std::string>(std::vector<Diagnostic>(file.diagnostics().begin(), file.diagnostics().end()));
        static const std::regex model_name(R"([A-Za-z0-9_]{1,63})");
        const std::string name = args["name"].is_string() ? args["name"].as_string() : echo::path_utf8(file.value().stem());
        if (!std::regex_match(name, model_name)) return job_failed("E_ARGS", "import_model: `name` is 1-63 letters, digits or underscores");
        const std::string shape_word = args["shape"].is_string() ? args["shape"].as_string() : "simplified";
        const std::optional<codecs::CollisionShape> shape = codecs::collision_shape_from_word(shape_word);
        if (!shape) return job_failed("E_ARGS", "import_model: `shape` is exact, convex, simplified, box, sphere or capsule");
        for (const char* flag : {"separate_objects", "lods", "keep_positions"}) {
            if (!args[flag].is_null() && !args[flag].is_bool()) return job_failed("E_FIELD_TYPE", std::string("import_model: ") + flag + " takes true or false");
        }
        const bool lods = args["lods"].is_bool() && args["lods"].as_bool();
        const bool keep_positions = args["keep_positions"].is_bool() && args["keep_positions"].as_bool();
        if (keep_positions && !args["at"].is_null()) return job_failed("E_ARGS", "import_model: give `at` or `keep_positions`, not both");
        Job& job = new_job(session, kind);
        job.import_name = name;
        const Json& at = args["at"];
        if (at.is_array() && at.size() == 3) {
            job.import_at = {static_cast<f32>(at[std::size_t{0}].as_number()), static_cast<f32>(at[std::size_t{1}].as_number()),
                             static_cast<f32>(at[std::size_t{2}].as_number())};
        }
        job.import_shape = *shape;
        job.import_keeps_positions = keep_positions;
        importers::ModelImportOptions options;
        options.file  = file.value();
        options.scale = static_cast<f32>(args["scale"].as_number(1.0));
        options.up    = args["up"].as_string() == "y" ? importers::UpAxis::Y : importers::UpAxis::Z;
        options.separate_objects = args["separate_objects"].is_bool() && args["separate_objects"].as_bool();
        options.keep_lods = lods;
        job.import_options = options;
        job.import = ui::app_async([options, names = launch_names(c)] {
            const foundation::ScopedIdNamer namer(names.document, names.game);
            return importers::import_model(options);
        });
        return job_json(job, false, 0).dump();
    }
    if (kind == "texture_prepare" && is_tint_request(args)) {
        Result<TintPrepare> request = texture_tint_request(c, args);
        if (!request.ok()) return Result<std::string>(std::vector<Diagnostic>(request.diagnostics().begin(), request.diagnostics().end()));
        Result<importers::DecodedChain> base = c.decode_tint_base(request.value().target.ref, request.value().tint);
        if (!base.ok()) return Result<std::string>(std::vector<Diagnostic>(base.diagnostics().begin(), base.diagnostics().end()));
        Job& job = new_job(session, kind);
        request.value().job = job_id(job.id);
        job.work = ui::app_async([request = std::move(request.value()), base = std::move(base.value()), names = launch_names(c)] {
            const foundation::ScopedIdNamer namer(names.document, names.game);
            return run_texture_tint(request, base);
        });
        return job_json(job, false, 0).dump();
    }
    if (kind == "paint_layers") return job_failed("E_ARGS", "ec_job has no kind paint_layers: the op material.layers {ref, set} bakes the layers and puts them on the material");
    if (kind == "texture_recipe" || kind == "material_import") {
        Result<std::function<Result<Json>()>> work = material_editor_job(c, kind, args);
        if (!work.ok()) return Result<std::string>(std::vector<Diagnostic>(work.diagnostics().begin(), work.diagnostics().end()));
        Job& job = new_job(session, kind);
        job.work = ui::app_async(std::move(work.value()));
        return job_json(job, false, 0).dump();
    }
    if (kind == "texture_prepare") {
        Result<TexturePrepare> request = texture_prepare_request(c, args);
        if (!request.ok()) return Result<std::string>(std::vector<Diagnostic>(request.diagnostics().begin(), request.diagnostics().end()));
        Job& job = new_job(session, kind);
        request.value().job = job_id(job.id);
        job.work = ui::app_async([request = std::move(request.value()), names = launch_names(c)] {
            const foundation::ScopedIdNamer namer(names.document, names.game);
            return run_texture_prepare(request);
        });
        return job_json(job, false, 0).dump();
    }
    if (kind == "model_reimport") {
        const std::string name = args["name"].is_string() ? args["name"].as_string() : std::string{};
        const ui::ImportSources& sources = c.import_sources();
        const auto source = std::find_if(sources.begin(), sources.end(), [&](const ui::ImportSource& s) { return s.name == name; });
        if (source == sources.end()) {
            std::string known;
            for (const ui::ImportSource& s : sources) known += (known.empty() ? "" : ", ") + s.name;
            return job_failed("E_MODEL_UNKNOWN", "model_reimport: `name` is an imported model Library > Mine lists (" + (known.empty() ? std::string("this level has none") : known) + ")");
        }
        if (source->origin.blockout) {
            return job_failed("E_ARGS", "model_reimport: " + name + " is a blockout shape the editor made, not a file; change it with blockout.set");
        }
        ui::ImportSource from = *source;
        if (args["file"].is_string()) {
            const ContentServices& services = content_services();
            const Result<fs::path> file = checked_input_file(args["file"].as_string(), services.install_root ? services.install_root() : fs::path{});
            if (!file.ok()) return Result<std::string>(std::vector<Diagnostic>(file.diagnostics().begin(), file.diagnostics().end()));
            from.origin.file = file.value();
            from.origin.not_chosen.clear();
        } else if (!from.origin.not_chosen.empty()) {
            return job_failed("E_PATH", "model_reimport: the user has not chosen " + path_utf8(from.origin.not_chosen) + " on this PC, so it is not read; name the file in `file`");
        }
        Job& job = new_job(session, kind);
        job.reimport.emplace(c.session(), from, args["force"].is_bool() && args["force"].as_bool());
        return job_json(job, false, 0).dump();
    }
    if (kind == "probe_fit") {
        Job& job = new_job(session, kind);
        job.fit_against = layout_revision(c);
        job.probe_fit   = ui::app_async([snapshot = ui::snapshot_for_export(c.session()), names = launch_names(c)] {
            const foundation::ScopedIdNamer namer(names.document, names.game);
            return ui::fit_probes_to_layout(snapshot);
        });
        return job_json(job, false, 0).dump();
    }
    if (kind == "vis_check") {
        Status refused;
        std::shared_ptr<ui::VisCheckRun> run = ui::start_vis_check(c, refused);
        if (!run) return Result<std::string>(std::vector<Diagnostic>(refused.diagnostics().begin(), refused.diagnostics().end()));
        Job& job = new_job(session, kind);
        job.vis  = std::move(run);
        return job_json(job, false, 0).dump();
    }
    if (kind == "vis_suggest") {
        Status refused;
        std::shared_ptr<ui::VisRoomsRun> run = ui::start_vis_rooms(c, refused);
        if (!run) return Result<std::string>(std::vector<Diagnostic>(refused.diagnostics().begin(), refused.diagnostics().end()));
        Job& job  = new_job(session, kind);
        job.rooms = std::move(run);
        return job_json(job, false, 0).dump();
    }
    return job_failed("E_ARGS", "ec_job kind is " + job_kind_list());
}

void start_approved_export(ui::EditorController& c, Job& job, const InstallRequest& request) {
    const std::string      map    = request.map.empty() ? script_map_name(c) : request.map;
    const Result<fs::path> output = project_output(map);
    if (!output.ok()) {
        job.state = "failed";
        job.log.push_back(output.diagnostics().front().message);
        return;
    }
    start_export(c, job, output.value(), map, true);
}

void start_approved_play(ui::EditorController& c, Job& job, const InstallRequest& request, InstallKind kind) {
    const std::string map = request.map.empty() ? script_map_name(c) : request.map;
    if (!kfclvl::is_valid_map_name(map)) {
        job.state = "failed";
        job.log.push_back(kMapNameRule);
        return;
    }
    ui::JobRequest play = job_request(c, ui::JobKind::Play, map);
    play.stage_only     = kind == InstallKind::PlayStageOnly;
    play.start          = request.start;
    if (const std::string stock = stock_replacement_notice(c, ui::JobKind::Play, map); !stock.empty()) {
        job.log.push_back(stock);
        job.warnings.push(stock_replacement_warning(stock));
    }
    start_play(c, job, std::move(play));
}

Result<ProjectStep> step_failed(std::span<const Diagnostic> why) { return Result<ProjectStep>(std::vector<Diagnostic>(why.begin(), why.end())); }

void finish_project_job(Job& job, const Result<ProjectStep>& step, std::string done_line) {
    for (const Diagnostic& d : step.diagnostics()) job.log.push_back(log_line(d));
    if (!step.ok()) {
        job.state = "failed";
        return;
    }
    switch (step.value()) {
    case ProjectStep::Done:
        job.state = "done";
        job.log.push_back(std::move(done_line));
        break;
    case ProjectStep::Cancelled:
        job.state = "cancelled";
        job.log.push_back("The user chose Cancel when asked about unsaved changes, so the current map stays open.");
        break;
    }
}

// A map that would not open may have an autosave beside it (a damaged file, W6b-UI-3). The failed job's `error` (its
// last line) names it, so the assistant can ask again with from "autosave".
void note_autosave_beside(Job& job, const fs::path& path) {
    if (job.state != "failed") return;
    std::error_code ec;
    const fs::path  autosave = persist::autosave_path_for(path);
    if (!fs::is_regular_file(autosave, ec)) return;
    if (job.log.empty()) job.log.emplace_back("The map did not open.");
    job.log.back() += " Its autosave " + path_utf8(autosave) + " is beside it: start open_project again with \"from\":\"autosave\" "
                      "to ask the user to open that instead (the map file stays as it is until the user saves).";
}

void run_open_autosave(Job& job, const InstallRequest& request, const fs::path& path) {
    job.result.set("from", request.from);
    const ContentServices& services = content_services();
    const auto& open = g_mutant_ops6_autosave_opens_map ? services.open_project : services.open_autosave;
    if (!open) {
        finish_project_job(job, step_failed(std::vector<Diagnostic>{agent_error("E_UNAVAILABLE", "This editor cannot open an autosave for the assistant")}), {});
        return;
    }
    finish_project_job(job, open(path), "Opened the autosave of " + request.map + ". Saving replaces the map file with it.");
}

void run_open_project(ui::EditorController& c, Job& job, const InstallRequest& request) {
    job.result.set("map", request.map);
    job.result.set("file", request.destination);
    const fs::path         path     = path_from_utf8(request.destination);
    const ContentServices& services = content_services();
    if (request.from == "autosave") {
        run_open_autosave(job, request, path);
        return;
    }
    if (g_mutant_ops6_skip_unsaved) {
        const Status opened = c.open_project(path);
        finish_project_job(job, opened.ok() ? Result<ProjectStep>(ProjectStep::Done) : step_failed(opened.diagnostics()), "Opened " + request.map + ".");
        return;
    }
    if (!services.open_project) {
        finish_project_job(job, step_failed(std::vector<Diagnostic>{agent_error("E_UNAVAILABLE", "The assistant can't open a map in this editor")}), {});
        return;
    }
    finish_project_job(job, services.open_project(path), "Opened " + request.map + ".");
    note_autosave_beside(job, path);
}

std::set<std::string> template_names() {
    std::set<std::string> names;
    for (const ui::UserTemplate& t : ui::user_templates()) names.insert(t.name);
    return names;
}

// Home's "Save this map as a template": a copy of the open map as it is on screen; the map, its file and its unsaved
// state are left as they are.
void run_save_template(ui::EditorController& c, Job& job, const InstallRequest& request) {
    job.result.set("map", request.destination);
    const std::set<std::string> before = template_names();
    Status saved;
    if (g_mutant_ops6_template_saves_map) {
        const fs::path folder = ui::user_templates_dir() / path_from_utf8(request.map);
        std::error_code ec;
        fs::create_directories(folder, ec);
        saved = c.save_project(folder / path_from_utf8(request.map + ".emk2"));
    } else {
        saved = ui::save_as_template(c, request.map);
    }
    for (const Diagnostic& d : saved.diagnostics()) job.log.push_back(log_line(d));
    if (!saved.ok()) {
        job.state = "failed";
        return;
    }
    // A taken name gets a suffix; the new folder is the one that was not there before.
    std::string made = request.map;
    for (const std::string& name : template_names()) {
        if (!before.contains(name)) made = name;
    }
    job.result.set("template", made);
    job.state = "done";
    job.log.push_back("Saved " + request.destination + " as the template " + made + "; New Map lists it under My templates.");
}

void run_new_project(Job& job, const InstallRequest& request) {
    job.result.set("map", request.map);
    job.result.set("from", request.from);
    const ContentServices& services = content_services();
    if (!services.new_project) {
        finish_project_job(job, step_failed(std::vector<Diagnostic>{agent_error("E_UNAVAILABLE", "The assistant can't start a new map in this editor")}), {});
        return;
    }
    finish_project_job(job, services.new_project(request.from, request.map), "Made the new map " + request.map + ".");
}

}  // namespace

shell::UserIntent agent_intent_for_request() {
    if (!shell::on_intent_thread() || !in_main_pump()) return shell::UserIntent();
    return shell::UserIntent(shell::SolveOrigin::Agent, shell::intent_frame());
}

Result<ui::PlayStart> parse_play_start(const Json& start) {
    ui::PlayStart out;
    if (start.is_null()) return out;
    const auto refused = [](std::string why) { return Result<ui::PlayStart>(std::vector<Diagnostic>{agent_error("E_ARGS", std::move(why))}); };
    if (!start.is_object()) return refused("start is {from, spawn?, at?, yaw?}");
    const std::string from = start["from"].is_string() ? start["from"].as_string() : std::string("default");
    if (from == "camera") {
        const Json& at = start["at"];
        if (!at.is_array() || at.size() != 3 || !at[std::size_t{0}].is_number() || !at[std::size_t{1}].is_number() || !at[std::size_t{2}].is_number()) {
            return refused("start from camera needs at: [x, y, z], the camera's position in metres");
        }
        out.kind = ui::PlayStart::Camera;
        out.at   = {static_cast<f32>(at[std::size_t{0}].as_number()), static_cast<f32>(at[std::size_t{1}].as_number()),
                    static_cast<f32>(at[std::size_t{2}].as_number())};
        out.yaw  = static_cast<float>(start["yaw"].as_number(0.0));
    } else if (from == "spawn") {
        if (!start["spawn"].is_number()) return refused("start from spawn needs spawn: the spawn point's actor id (scene.find kind spawn)");
        out.kind  = ui::PlayStart::Spawn;
        out.spawn = static_cast<ActorId>(static_cast<u32>(start["spawn"].as_number()));
    } else if (from != "default") {
        return refused("start.from is \"default\", \"camera\" or \"spawn\"");
    }
    return out;
}

Result<fs::path> checked_input_file(const std::string& path, const fs::path& install_root) {
    const auto refuse = [](std::string message) { return Result<fs::path>(std::vector<Diagnostic>{agent_error("E_PATH", std::move(message))}); };
    if (g_mutant_path_unchecked) return fs::path(path);
    if (path.empty()) return refuse("`file` is the model file's full path");
    const Result<fs::path> local = checked_local_path(path, "file");
    if (!local.ok()) return local;
    const fs::path& p = local.value();
    std::error_code ec;
    for (fs::path at = p; !at.empty() && at != at.root_path(); at = at.parent_path()) {
        if (fs::is_symlink(at, ec)) return refuse("Paths through a symbolic link are refused");
    }
    if (!fs::is_regular_file(p, ec)) return refuse("No file is at that path");
    if (inside(p, install_root)) return refuse("Files inside the game folder are refused");
    if (!importers::is_model_file(p)) return refuse("import_model reads " + importers::model_file_extensions_text() + " files");
    if (std::string needs = importers::model_file_needs(p); !needs.empty()) return refuse(std::move(needs));
    return p;
}

struct WaitView {
    std::string json, state, line;
    double      pct{};
    std::size_t lines{};
};

// ec_job wait: holds the call (on its worker, never the main thread) until the job leaves "running", sending a
// progress notification whenever the percent or the log moves, so agents need not poll. The client's cancel or the
// timeout ends the wait, not the job.
mcp::ToolResult wait_for_job(Bridge& b, const mcp::CallContext& ctx, u32 id, std::chrono::seconds limit) {
    const auto  give_up = std::chrono::steady_clock::now() + limit;
    double      sent_pct   = -1;
    std::size_t sent_lines = 0;
    for (;;) {
        MainResult<WaitView> pending = b.on_main<WaitView>(
            [id, session = ctx.session](ui::EditorController& c) -> Result<WaitView> {
                const auto it = g_jobs.find(id);
                if (it == g_jobs.end() || it->second.session != session)
                    return Result<WaitView>(std::vector<Diagnostic>{agent_error("E_JOB_UNKNOWN", "No job j:" + std::to_string(id) + " belongs to this session")});
                Job& job = it->second;
                advance(c, job);
                return WaitView{wait_json(job).dump(), job.state, job.log.empty() ? std::string() : job.log.back(), job_pct(job), job.log.size()};
            },
            1.0);
        if (pending.wait_for(kMainTimeout) != std::future_status::ready) return mcp::retryable_error("E_BUSY", "The editor did not answer within 30 s");
        const Result<WaitView> r = pending.get();
        if (!r.ok()) return mcp::tool_error(r.diagnostics().front().code, r.diagnostics().front().message);
        const WaitView& v = r.value();
        if (v.state != "running") return {false, v.json, {}};
        if (ctx.progress && !g_mutant_wait_no_progress && (v.pct != sent_pct || v.lines != sent_lines)) {
            ctx.progress(v.pct, v.line);
            sent_pct   = v.pct;
            sent_lines = v.lines;
        }
        if ((ctx.cancelled && ctx.cancelled->load()) || std::chrono::steady_clock::now() >= give_up) return {false, v.json, {}};
        std::this_thread::sleep_for(100ms);
    }
}

mcp::ToolResult run_content_job(Bridge& b, const mcp::CallContext& ctx, const Json& args) {
    const std::string& op      = args["op"].as_string();
    const std::string  session = ctx.session;
    const std::chrono::seconds wait_limit{static_cast<i64>(std::clamp(args["timeout_s"].as_number(120.0), 1.0, 600.0))};
    if (op == "wait") {
        const std::optional<u32> id = parse_job(args["job"]);
        if (!id) return mcp::tool_error("E_ARGS", "`job` is the id ec_job start returned (\"j:<n>\")");
        return wait_for_job(b, ctx, *id, wait_limit);
    }
    std::function<Result<std::string>(ui::EditorController&)> body;
    if (op == "start") {
        body = [&b, session, args](ui::EditorController& c) { return start_job(b, c, session, args); };
    } else if (op == "list" || (op == "status" && !args.find("job"))) {
        const std::string kind = args["kind"].as_string(), state = args["state"].as_string();
        body = [session, kind, state](ui::EditorController& c) -> Result<std::string> {
            Json jobs = Json::array();
            for (auto& [id, job] : g_jobs) {
                if (job.session != session) continue;
                advance(c, job);
                if ((!kind.empty() && job.kind != kind) || (!state.empty() && job.state != state)) continue;
                Json row = Json::object();
                row.set("job", job_id(id));
                row.set("kind", job.kind);
                row.set("state", job.state);
                if (job.state == "running") row.set("pct", static_cast<u64>(job_pct(job)));
                if (job.result["file"].is_string()) row.set("file", job.result["file"]);
                if (job.state == "failed" && !job.log.empty()) row.set("error", job.log.back());
                jobs.push(std::move(row));
            }
            Json out = Json::object();
            out.set("ok", true);
            out.set("count", static_cast<u64>(jobs.size()));
            out.set("jobs", std::move(jobs));
            return out.dump();
        };
    } else if (op == "cancel" && !args.find("job") && args["kind"].is_string() && args["kind"].as_string() == "probe_check") {
        // The probe check is the editor's own coverage job (edits start it); no agent job runs one.
        body = [](ui::EditorController&) -> Result<std::string> {
            const std::function<bool()>& cancel = content_services().cancel_probe_check;
            Json out = Json::object();
            out.set("ok", true);
            out.set("kind", std::string("probe_check"));
            out.set("cancelled", cancel && !g_mutant_ops6_probe_check_cancel_off && cancel());
            return out.dump();
        };
    } else if (op == "cancel" && !args.find("job")) {
        const std::string kind = args["kind"].is_string() ? args["kind"].as_string() : std::string();
        const bool        bake = kind == "bake" || kind == "bake_preview" || kind == "bake_final";
        const bool        lighting = kind == "lighting_fit";
        if (!is_cancel_kind(kind)) {
            return mcp::tool_error("E_ARGS", "cancel takes `job` (\"j:<n>\"), or `kind` \"bake\", \"probe_fit\", \"probe_check\" or \"lighting_fit\" to stop the running one whoever started it");
        }
        body = [bake, lighting](ui::EditorController& c) -> Result<std::string> {
            // Settle the jobs first: one that already ended is done, not cancelled.
            for (auto& entry : g_jobs) advance(c, entry.second);
            const ContentServices&       services = content_services();
            const std::function<bool()>& cancel = bake ? services.cancel_bake : lighting ? services.cancel_lighting_fit : services.cancel_probe_fit;
            bool                         cancelled = cancel && !g_mutant_cancel_agent_jobs_only && cancel();
            for (auto& entry : g_jobs) {
                Job& job = entry.second;
                if (job.state == "running" && (bake ? job.bake : lighting ? job.lighting_serial != 0 : job.probe_fit.valid())) {
                    job.state = "cancelled";
                    cancelled = true;
                }
            }
            Json out = Json::object();
            out.set("ok", true);
            out.set("kind", std::string(bake ? "bake" : lighting ? "lighting_fit" : "probe_fit"));
            out.set("cancelled", cancelled);
            return out.dump();
        };
    } else if (op == "status" || op == "result" || op == "log" || op == "cancel" || op == "play_without_bake") {
        const std::optional<u32> id = parse_job(args["job"]);
        if (!id) return mcp::tool_error("E_ARGS", "`job` is the id ec_job start returned (\"j:<n>\" or \"approval:<n>\")");
        const std::size_t since = static_cast<std::size_t>(args["since"].as_number(0));
        body = [op, session, id, since](ui::EditorController& c) -> Result<std::string> {
            const auto it = g_jobs.find(*id);
            if (it == g_jobs.end() || it->second.session != session) return job_failed("E_JOB_UNKNOWN", "No job j:" + std::to_string(*id) + " belongs to this session");
            Job& job = it->second;
            if (op == "cancel" && job.state == "running") {
                if (job.play) job.play->cancel();
                else if (job.vis) job.vis->cancel = true;   // advance() reads the cancelled result
                else if (job.rooms) job.rooms->cancel = true;
                else {
                    const ContentServices& services = content_services();
                    if (job.bake && services.cancel_bake) services.cancel_bake();
                    // Only the solve this job started: a later one belongs to whoever started it.
                    if (job.lighting_serial != 0 && services.cancel_lighting_fit && services.lighting_fit_outcome &&
                        services.lighting_fit_outcome().serial == job.lighting_serial)
                        services.cancel_lighting_fit();
                    job.state = "cancelled";
                }
            }
            if (op == "play_without_bake") {
                if (!job.play || job.state != "running" || !job.play->can_play_without_bake()) {
                    return job_failed("E_JOB_STATE", "j:" + std::to_string(*id) + " is not a Play waiting for the GPU with an optional bake (its can_play_without_bake is not set)");
                }
                job.play->play_without_bake();
            }
            advance(c, job);
            return job_json(job, op == "log", since).dump();
        };
    } else {
        return mcp::tool_error("E_ARGS", "op is start, wait, status, list, result, log, cancel or play_without_bake");
    }
    MainResult<std::string> pending = b.on_main<std::string>(std::move(body), 1.0);
    if (pending.wait_for(kMainTimeout) != std::future_status::ready) return mcp::retryable_error("E_BUSY", "The editor did not answer within 30 s");
    const Result<std::string> r = pending.get();
    if (!r.ok()) {
        const Diagnostic& d = r.diagnostics().front();
        return mcp::tool_error(d.code, d.message);
    }
    if (op == "start" && args["wait"].as_bool()) {
        if (const std::optional<Json> started = Json::parse(r.value())) {
            if (const std::optional<u32> id = parse_job((*started)["job"])) {
                return wait_for_job(b, ctx, *id, wait_limit);
            }
        }
    }
    return {false, r.value(), {}};
}

void remember_install(u32 ticket, InstallRequest request) {
    const std::lock_guard lock(g_ticket_mutex);
    g_pending_installs[ticket] = std::move(request);
}

std::optional<std::string> job_of_ticket(u32 ticket) {
    const std::lock_guard lock(g_ticket_mutex);
    const auto it = g_ticket_jobs.find(ticket);
    return it == g_ticket_jobs.end() ? std::nullopt : std::optional<std::string>(job_id(it->second));
}

std::string_view install_job_kind(InstallKind kind) {
    switch (kind) {
    case InstallKind::Play: return "play";
    case InstallKind::PlayStageOnly: return "play_stage_only";
    case InstallKind::ExportIntoGame: return "export_into_game";
    case InstallKind::OpenProject: return "open_project";
    case InstallKind::NewProject: return "new_project";
    case InstallKind::SaveTemplate: return "save_template";
    }
    return "play";
}

Result<InstallRequest> project_request(const ui::EditorController& c, InstallKind kind, const Json& args) {
    const auto refuse = [](std::string code, std::string message) {
        return Result<InstallRequest>(std::vector<Diagnostic>{agent_error(std::move(code), std::move(message))});
    };
    InstallRequest request;
    request.kind            = kind;
    request.level_open      = c.session().is_open();
    request.at_request      = {c.document_generation(), 0};
    request.unchecked_known = true;   // nothing ships, so the card has no script parts to list
    if (kind == InstallKind::OpenProject) {
        const std::string& file = args["project"].as_string();
        if (file.empty()) return refuse("E_ARGS", "open_project takes `project`, the map's .emk2 file (full path)");
        const Result<fs::path> local = checked_local_path(file, "project");   // before anything looks the file up
        if (!local.ok()) return refuse(local.diagnostics().front().code, local.diagnostics().front().message);
        const fs::path& path = local.value();
        std::error_code ec;
        if (path.extension() != ".emk2") return refuse("E_PATH", "`project` is a map file, ending .emk2");
        const std::string from = args["from"].is_string() ? args["from"].as_string() : std::string();
        if (!from.empty() && from != "autosave") return refuse("E_ARGS", "open_project's `from` is \"autosave\" or left out");
        if (from == "autosave") {
            const fs::path autosave = persist::autosave_path_for(path);
            if (!fs::is_regular_file(autosave, ec)) return refuse("E_PATH", "No autosave is beside " + file);
            request.from   = from;
            request.notice = "The map file stays as it is until you save; saving replaces it with the autosave.";
        } else if (!fs::is_regular_file(path, ec)) {
            return refuse("E_PATH", "No map file is at " + file);
        }
        request.map         = path_utf8(path.stem());
        request.destination = path_utf8(path);
        return request;
    }
    if (kind == InstallKind::SaveTemplate) {
        if (!c.session().is_open()) return refuse("E_NO_LEVEL", "save_template saves the open map; open one first");
        const std::string name = args["name"].is_string() ? args["name"].as_string() : c.session().map_name();
        if (!std::regex_match(name, std::regex(R"([^\\/:*?"<>|]{1,63})")) || name.find_first_not_of(' ') == std::string::npos) {
            return refuse("E_ARGS", "save_template's `name` is 1-63 characters without \\ / : * ? \" < > |");
        }
        request.map         = name;
        request.destination = c.session().map_name();
        if (c.session().dirty()) request.notice = "The template holds the map as it is on screen, unsaved changes included.";
        return request;
    }
    const std::string& name = args["name"].as_string();
    if (!std::regex_match(name, std::regex(R"([A-Za-z0-9_]{1,63})"))) return refuse("E_ARGS", "new_project takes `name`: 1-63 letters, digits or underscores");
    const std::string from = args["from"].is_string() ? args["from"].as_string() : std::string("blank:");
    if (!from.starts_with("blank:") && !from.starts_with("starter:") && !from.starts_with("mine:") && !from.starts_with("level:")) {
        return refuse("E_ARGS", "`from` is \"blank:<key>\", \"starter:<key>\", \"mine:<template name>\" or \"level:<game level>\"");
    }
    if (from.starts_with("blank:") || from.starts_with("starter:")) {   // the New map window waits for these too
        const ui::GeneratedContentStatus starts = ui::generated_content_status();
        if (starts.state == ui::GeneratedState::Working) {
            return refuse("E_BUSY", "The editor is still making its blank and starter maps from the game files, once per game version, which takes a few minutes. "
                                    "Ask again in 30 s, or start from \"level:<game level>\" now");
        }
        if (starts.state == ui::GeneratedState::Failed) return refuse("E_UNAVAILABLE", starts.message);
    }
    request.map  = name;
    request.from = from;
    // A stock name is accepted, with the notice File > New gives.
    if (c.session().is_stock_name(name)) {
        request.notice = name + " is a game level's name. The new map replaces that level when you Play or Export it; Save as a copy is offered then.";
    }
    return request;
}

void on_install_decided(Bridge& b, u32 ticket, ApprovalState state) {
    InstallRequest request;
    {
        const std::lock_guard lock(g_ticket_mutex);
        const auto it = g_pending_installs.find(ticket);
        if (it == g_pending_installs.end()) return;
        request = std::move(it->second);
        g_pending_installs.erase(it);
    }
    if (state != ApprovalState::Approved) return;
    ui::EditorController& c = b.controller();
    const InstallKind kind = g_mutant_ops6_default_play && is_project_request(request.kind) ? InstallKind::Play : request.kind;
    Job& job = new_job(request.session, std::string(install_job_kind(kind)));
    switch (kind) {
    case InstallKind::Play:
    case InstallKind::PlayStageOnly: start_approved_play(c, job, request, kind); break;
    case InstallKind::ExportIntoGame: start_approved_export(c, job, request); break;
    case InstallKind::OpenProject: run_open_project(c, job, request); break;
    case InstallKind::NewProject: run_new_project(job, request); break;
    case InstallKind::SaveTemplate: run_save_template(c, job, request); break;
    }
    const std::lock_guard lock(g_ticket_mutex);
    g_ticket_jobs[ticket] = job.id;
}

std::vector<UncheckedPart> unchecked_for(const ui::EditorController& c, const std::string& map) {
    return ui::preview_unchecked(c.document(), c.session().graphs().get(), &c.session().project_events(), map);
}

Json unchecked_rows(std::span<const UncheckedPart> parts) {
    Json rows = Json::array();
    for (const UncheckedPart& p : parts) {
        Json row = Json::array();
        row.push(p.graph);
        row.push(static_cast<u64>(p.node));
        row.push(p.type);
        row.push(p.why);
        rows.push(std::move(row));
    }
    return rows;
}

Json unchecked_warnings(std::span<const UncheckedPart> parts) {
    Json out = Json::array();
    if (parts.empty() || g_mutant_mcp_start_no_warning) return out;
    Json warning = Json::object();
    warning.set("code", "SCR.UNCHECKED_PARTS");
    warning.set("message", std::to_string(parts.size()) + " script part(s) have no proof they run as the game's own scripts do. "
                           "The export carries them; tell the user which, every time.");
    warning.set("unchecked", unchecked_rows(parts));
    out.push(std::move(warning));
    return out;
}

std::vector<std::string> unchecked_lines(std::span<const UncheckedPart> parts) {
    std::vector<std::string> out;
    for (const UncheckedPart& p : parts) out.push_back(ui::graph_display_name(p.graph) + ": node " + std::to_string(p.node) + " " + p.type + " (" + p.why + ")");
    return out;
}

void start_waiting_jobs(ui::EditorController& c) {
    for (auto& [id, job] : g_jobs) {
        if (job.waiting) advance(c, job);
    }
}

void clear_content_jobs() {
    g_jobs.clear();
    clear_prepared_textures();
    const std::lock_guard lock(g_ticket_mutex);
    g_pending_installs.clear();
    g_ticket_jobs.clear();
}

bool is_job_kind(std::string_view kind) { return std::ranges::find(kJobKinds, kind) != std::end(kJobKinds); }

bool is_cancel_kind(std::string_view kind) {
    return kind == "bake" || kind == "bake_preview" || kind == "bake_final" || kind == "probe_fit" || kind == "probe_check" || kind == "lighting_fit";
}

}  // namespace echo::agent

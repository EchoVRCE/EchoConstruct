// Agent parity for File > Open Quest Level and the Quest report: the assistant sets the Quest data folder, lists its
// levels and opens one through the controller's Quest library, reads the last Quest export's report and applies its
// fixes and export targets, through the same state and calls the menu and the Quest report window use.
#include <cstdio>
#include <cstdlib>
#include <string>
#include <echo/persistence/minted_name.hpp>
#include <echo/quest/quest_preflight.hpp>
#include <echo/quest/report.hpp>
#include <ui/controller.hpp>
#include <ui/map_cost.hpp>
#include <ui/quest_report_view.hpp>
#include <ui/quest_library.hpp>
#include <ui/session.hpp>
#include "json_util.hpp"
#include "op_registry.hpp"
#include "texture_files.hpp"

namespace echo::agent {

// Must-fail seam (quest_targets_op_tests --mutant runtime-dropped): quest.targets.set validates runtime but keeps the old one.
bool g_mutant_targets_drop_runtime = false;

namespace {

Result<OpResult> refused(const Status& status) {
    return Result<OpResult>(std::vector<Diagnostic>(status.diagnostics().begin(), status.diagnostics().end()));
}

Json level_row(const ui::QuestLevel& level) {
    Json row = Json::object();
    row.set("level", level.quest_name);
    row.set("pc_twin", level.pc_twin);
    row.set("pc_parent", level.pc_parent);
    row.set("mode", level.mode_family);
    row.set("opens", level.unavailable_reason.empty());
    if (!level.unavailable_reason.empty()) row.set("reason", level.unavailable_reason);
    return row;
}

Json open_json(const ui::QuestLibrary::OpenOutcome& open) {
    Json j = Json::object();
    j.set("level", open.level);
    j.set("state", open.state);
    if (!open.message.empty()) j.set("message", open.message);
    return j;
}

Json library_json(const ui::QuestLibrary& library) {
    Json j = Json::object();
    j.set("packages", path_utf8(library.packages().filename()));   // names only: where the user's folders stand is theirs
    Json levels = Json::array();
    for (const ui::QuestLevel& level : library.levels()) levels.push(level_row(level));
    j.set("levels", std::move(levels));
    if (const auto& last = library.last_open()) j.set("open", open_json(*last));
    if (const auto progress = library.open_progress()) {
        Json opening = Json::object();
        opening.set("level", progress->level);
        opening.set("textures_done", double(progress->textures_done));
        opening.set("textures_total", double(progress->textures_total));
        opening.set("cancelling", progress->cancelling);
        j.set("opening", std::move(opening));
    }
    return j;
}

Result<OpResult> run_level_cancel(OpContext& ctx, const Json&) {
    ui::QuestLibrary& library = ctx.shell.quest_library();
    if (ctx.dry_run) return OpResult{};
    if (!library.cancel_open()) return failed("E_UNAVAILABLE", "quest.level.cancel: no Quest level is being opened");
    OpResult result;
    result.value_json = library_json(library).dump();
    return result;
}

Result<OpResult> run_source_set(OpContext& ctx, const Json& args) {
    if (!args["path"].is_string() || args["path"].as_string().empty()) return failed("E_ARGS", "quest.source.set: `path` names the Quest data folder");
    for (const char* key : {"path", "corpus"}) {
        if (!args[key].is_string()) continue;
        if (const auto local = checked_local_path(args[key].as_string(), key); !local.ok()) return failed_from(local);
    }
    const std::filesystem::path corpus = args["corpus"].is_string() ? std::filesystem::path(path_from_utf8(args["corpus"].as_string())) : ctx.shell.session().corpus();
    if (ctx.dry_run) return OpResult{};
    ui::QuestLibrary& library = ctx.shell.quest_library();
    const Status status = library.set_source(path_from_utf8(args["path"].as_string()), corpus);
    if (!status.ok()) return refused(status);
    OpResult result;
    result.value_json = library_json(library).dump();
    return result;
}

// Opening replaces the document, so the op queues the open and the editor runs it next frame as the menu's
// click does: the same unsaved-changes prompt, then open_library_quest_level.
Result<OpResult> run_level_open(OpContext& ctx, const Json& args) {
    const std::string& name = args["level"].as_string();
    if (name.empty()) return failed("E_ARGS", "quest.level.open: `level` names a level of the quest_levels read");
    ui::QuestLibrary& library = ctx.shell.quest_library();
    if (!library.source()) return failed("E_UNAVAILABLE", "quest.level.open: no Quest data folder is set; run quest.source.set first");
    const ui::QuestLevel* level = library.find(name);
    if (!level) return failed("E_ARGS", "quest.level.open: " + name + " is not a level of the Quest data; the quest_levels read lists them");
    if (!level->unavailable_reason.empty()) return failed("E_UNAVAILABLE", "quest.level.open: " + name + " cannot be opened: " + level->unavailable_reason);
    if (ctx.dry_run) return OpResult{};
    library.request_open(name);
    Json j = open_json(*library.last_open());
    j.set("message", "queued: the editor converts it in the background, then opens it; read quest_levels (opening: textures done of total; "
                     "open.state: opened, refused or cancelled) to see the result");
    OpResult result;
    result.value_json = j.dump();
    return result;
}

Result<std::string> read_quest_levels(const ReadContext& ctx, const Json&) {
    return library_json(ctx.shell->quest_library()).dump();
}

// The Quest conversion report (QUEST_EXPORT_DESIGN §6.4): the same rows, fixes and settings the Quest report
// window, the Checks panel and the Inspector's Quest card show, through the same ui:: calls.

Json fix_rows(const quest::ConversionEntry& e) {
    Json fixes = Json::array();
    for (const ui::QuestFix& fix : ui::quest_fixes_for(e.rule)) {
        Json row = Json::object();
        row.set("choice", std::string(fix.fix_key));
        if (!fix.label.empty()) row.set("label", std::string(fix.label));
        row.set("hint", ui::quest_fix_hint(fix, e));
        if (fix.kind == ui::PreflightFix::QuestReplaceModel) row.set("needs", "asset");
        if (fix.kind == ui::PreflightFix::QuestTextureCap) row.set("needs", "cap");
        if (fix.kind != ui::PreflightFix::None && !ui::quest_fix_edits_layer(fix.kind)) row.set("opens", "Quest export settings");
        fixes.push(std::move(row));
    }
    return fixes;
}

Json settings_json(const ui::EditorController& c) {
    const ui::EditorSession&           session = c.session();
    const persist::ExportTargets       targets = session.export_targets();
    const persist::QuestExportSettings quest = session.quest_export();
    Json j = Json::object();
    Json list = Json::array();
    if (targets.pc) list.push(Json("pc"));
    if (targets.quest) list.push(Json("quest"));
    j.set("targets", std::move(list));
    j.set("headset_level", quest.headset_level.value_or(std::string()));
    j.set("headset_test_pack", quest.headset_test_pack);
    j.set("runtime", std::string(quest::quest_runtime_name(quest.runtime)));
    return j;
}

// The Checks panel's "Before export" lines, all of them, from the cost meter; null until the first measure.
Json preflight_json() {
    const std::shared_ptr<const ui::MapCost> cost = ui::map_cost_meter().snapshot();
    if (cost == nullptr) return Json();
    Json lines = Json::array();
    for (const quest::QuestPreflightLine& l : cost->quest_preflight) {
        Json row = Json::object();
        row.set("code", l.code);
        row.set("severity", l.severity == Severity::Blocking ? "blocking" : l.severity == Severity::Warning ? "warning" : "info");
        row.set("message", l.message);
        if (!l.hint.empty()) row.set("hint", l.hint);
        Json nodeids = Json::array();
        for (const u64 nodeid : l.nodeids) nodeids.push(id_json(HexKey(nodeid)));
        row.set("nodeids", std::move(nodeids));
        lines.push(std::move(row));
    }
    return lines;
}

Result<std::string> read_quest_report(const ReadContext& ctx, const Json&) {
    const ui::QuestReportSnapshot& last = ui::last_quest_report();
    Json j = settings_json(*ctx.shell);
    j.set("preflight", preflight_json());
    if (!last.report) {
        j.set("report", Json());
        j.set("message", "no Quest export yet: export with the quest target (ec_job export) and read again");
        return j.dump();
    }
    const ui::QuestReportCounts n = ui::count_quest_report(*last.report);
    j.set("kind", last.kind == ui::QuestReportKind::Prediction ? "prediction" : "export");
    j.set("level", last.level);
    j.set("as_of", last.as_of);
    j.set("folder", path_utf8(last.folder.filename()));
    j.set("summary", ui::quest_report_summary(n));
    Json counts = Json::object();
    counts.set("converted", double(n.converted));
    counts.set("dropped", double(n.dropped));
    counts.set("overrides", double(n.overrides));
    counts.set("unverified", double(n.unverified));
    counts.set("cosmetics_unverified", double(n.cosmetics));
    counts.set("warnings", double(n.warnings));
    j.set("counts", std::move(counts));
    Json stops = Json::array();
    for (const Diagnostic& d : last.report->hard_stops()) {
        Json row = Json::object();
        row.set("code", d.code);
        row.set("message", without_folders(d.message));
        if (d.subject_id != 0) set_id(row, "subject", HexKey(d.subject_id, foundation::k0xHex16), d.subject_kind);
        else if (!d.subject.empty()) row.set("subject", persistence::shown_actor_name(d.subject));
        stops.push(std::move(row));
    }
    j.set("hard_stops", std::move(stops));
    Json entries = Json::array();
    for (const u32 i : ui::quest_report_order(*last.report)) {
        const quest::ConversionEntry& e = last.report->entries()[i];
        Json row = Json::object();
        row.set("id", double(e.id));
        row.set("group", std::string(ui::quest_report_group_title(ui::quest_report_group(e))));
        row.set("rule", e.rule);
        row.set("severity", e.severity == Severity::Warning ? "warning" : "info");
        row.set("family", e.family);
        if (e.subject_id != 0) set_id(row, "subject", HexKey(e.subject_id, foundation::k0xHex16), e.subject_kind);
        else row.set("subject", persistence::shown_actor_name(e.subject));
        if (e.actor != 0) set_id(row, "actor", HexKey(e.actor), IdKind::Actor);
        row.set("text", without_folders(quest::render_entry(e)));
        if (!e.reason.empty()) row.set("reason", without_folders(e.reason));
        if (!e.go_to.empty()) row.set("go_to", e.go_to);
        row.set("fixes", fix_rows(e));
        entries.push(std::move(row));
    }
    j.set("entries", std::move(entries));
    return j.dump();
}

const quest::ConversionEntry* entry_by_id(u32 id) {
    const ui::QuestReportSnapshot& last = ui::last_quest_report();
    if (!last.report) return nullptr;
    for (const quest::ConversionEntry& e : last.report->entries())
        if (e.id == id) return &e;
    return nullptr;
}

Result<OpResult> run_quest_fix(OpContext& ctx, const Json& args) {
    if (!args["entry"].is_number() || !args["choice"].is_string())
        return failed("E_ARGS", "quest.fix: {entry: <id from the quest_report read>, choice: <one of that entry's fixes>}");
    const quest::ConversionEntry* e = entry_by_id(static_cast<u32>(args["entry"].as_number()));
    if (e == nullptr) return failed("E_ARGS", "quest.fix: no entry with that id in the last Quest report; read quest_report again");
    const std::string&  choice = args["choice"].as_string();
    const ui::QuestFix* fix = ui::find_quest_fix(e->rule, choice);
    if (fix == nullptr) return failed("E_ARGS", "quest.fix: entry " + std::to_string(e->id) + " (" + e->rule + ") has no fix " + choice + "; its fixes are in quest_report");
    if (fix->kind == ui::PreflightFix::None) return failed("E_UNAVAILABLE", "quest.fix: " + e->rule + " has no one-click fix: " + ui::quest_fix_hint(*fix, *e));
    if (!ui::quest_fix_edits_layer(fix->kind)) return failed("E_UNAVAILABLE", "quest.fix: " + std::string(fix->label) + " is done outside the editor: " + ui::quest_fix_hint(*fix, *e));
    ui::QuestFixChoice picked;
    if (args["asset"].is_string()) picked.asset = std::strtoull(args["asset"].as_string().c_str(), nullptr, 16);
    if (args["cap"].is_number()) picked.texture_cap = static_cast<u32>(args["cap"].as_number());
    const Status done = ui::apply_quest_fix(ctx.shell, *e, *fix, picked);
    if (!done.ok()) return refused(done);
    Json j = Json::object();
    j.set("applied", std::string(fix->fix_key));
    j.set("entry", double(e->id));
    j.set("message", "the Quest overrides changed (one undo step); export to Quest again to see the new report");
    OpResult result;
    result.value_json = j.dump();
    return result;
}

Result<OpResult> run_targets_set(OpContext& ctx, const Json& args) {
    ui::EditorSession&     session = ctx.shell.session();
    persist::ExportTargets targets = session.export_targets();
    if (args["targets"].is_array()) {
        targets = {false, false};
        for (const Json& t : args["targets"].items()) {
            if (t.as_string() == "pc") targets.pc = true;
            else if (t.as_string() == "quest") targets.quest = true;
            else return failed("E_ARGS", "quest.targets.set: targets lists \"pc\" and/or \"quest\"");
        }
        if (!targets.pc && !targets.quest) return failed("E_ARGS", "quest.targets.set: at least one target stays on");
    }
    persist::QuestExportSettings quest = session.quest_export();
    if (args["headset_level"].is_string()) quest.headset_level = args["headset_level"].as_string();
    // Json's operator[] reads an absent key as null: only an explicit null clears the level.
    if (const Json* level = args.find("headset_level"); level != nullptr && level->is_null()) quest.headset_level.reset();
    if (args["headset_test_pack"].is_bool()) quest.headset_test_pack = args["headset_test_pack"].as_bool();
    if (const Json* name = args.find("runtime")) {
        const std::optional<persist::QuestRuntime> runtime = name->is_string() ? quest::parse_quest_runtime(name->as_string()) : std::nullopt;
        if (!runtime) return failed("E_ARGS", "quest.targets.set: runtime is \"stock\" or \"nevr\"");
        if (!g_mutant_targets_drop_runtime) quest.runtime = *runtime;
    }
    if (ctx.dry_run) return OpResult{};
    session.set_export_targets(targets);
    session.set_quest_export(std::move(quest));
    OpResult result;
    result.value_json = settings_json(ctx.shell).dump();
    return result;
}

const bool registered = [] {
    OpDef source;
    source.name = "quest.source.set";
    source.signature = "quest.source.set {path, corpus?}";
    source.summary = "Sets the Quest data folder File > Open opens Quest levels from (the Android packages) and lists its levels "
                     "against the PC game files (`corpus`, default the session's). Returns the quest_levels read.";
    source.schema_json = R"({"type":"object","properties":{"path":{"type":"string"},"corpus":{"type":"string"}},"required":["path"]})";
    source.examples = {R"({"op":"quest.source.set","path":"D:\\quest\\rad15\\android"})"};
    source.undoable = false;
    source.batchable = false;
    source.run = run_source_set;
    register_op(std::move(source));

    OpDef open;
    open.name = "quest.level.open";
    open.signature = "quest.level.open {level}";
    open.summary = "Opens a level of the Quest data folder as File > Open does: converted on first use, then opened like a PC "
                   "stock level. Returns state \"pending\": the editor converts it in the background (asking first when the open map has "
                   "unsaved changes; quest_levels' `opening` counts textures, quest.level.cancel stops it), and the quest_levels read's `open` "
                   "then says opened, refused (with why) or cancelled.";
    open.schema_json = R"({"type":"object","properties":{"level":{"type":"string"}},"required":["level"]})";
    open.examples = {R"({"op":"quest.level.open","level":"mpl_arena_a_lowspec"})"};
    open.undoable = false;
    open.batchable = false;
    open.run = run_level_open;
    register_op(std::move(open));

    OpDef cancel;
    cancel.name = "quest.level.cancel";
    cancel.signature = "quest.level.cancel {}";
    cancel.summary = "Stops the Quest open that is converting in the background, as its progress window's Cancel does; the open map "
                     "stays. Returns the quest_levels read; its `open` then says cancelled.";
    cancel.schema_json = R"({"type":"object","properties":{}})";
    cancel.examples = {R"({"op":"quest.level.cancel"})"};
    cancel.undoable = false;
    cancel.batchable = false;
    cancel.run = run_level_cancel;
    register_op(std::move(cancel));

    ReadKindDef levels;
    levels.kind = "quest_levels";
    levels.signature = "quest_levels {}";
    levels.summary = "The Quest data folder and its levels: level, pc_twin, pc_parent, mode, opens, and the reason one cannot open; `open` is the latest open (level, state pending | opened | refused | cancelled, message); `opening` is the background open while it runs (level, textures_done, textures_total, cancelling).";
    levels.main_thread = true;
    levels.run = read_quest_levels;
    register_read_kind(std::move(levels));

    OpDef fix;
    fix.name = "quest.fix";
    fix.signature = "quest.fix {entry, choice, asset?, cap?}";
    fix.summary = "Applies one fix of a quest_report entry, as its button in the Quest report does: `choice` is one of the entry's fixes "
                  "(hide, replace_model with `asset` hex, keep_raw, take_suggestion, texture_cap with `cap` 2048/1024/512/256, "
                  "remove_override). One undo step on the project's Quest overrides; export again to see the new report. "
                  "Refuses an entry whose fix is none (its hint says what to do).";
    fix.schema_json = R"({"type":"object","properties":{"entry":{"type":"number"},"choice":{"type":"string"},"asset":{"type":"string"},"cap":{"type":"number"}},"required":["entry","choice"]})";
    fix.examples = {R"({"op":"quest.fix","entry":3,"choice":"hide"})", R"({"op":"quest.fix","entry":7,"choice":"texture_cap","cap":1024})"};
    fix.undoable = true;
    fix.batchable = false;
    fix.run = run_quest_fix;
    register_op(std::move(fix));

    OpDef targets;
    targets.name = "quest.targets.set";
    targets.signature = "quest.targets.set {targets?, headset_level?: string|null, headset_test_pack?: bool, runtime?: \"stock\"|\"nevr\"}";
    targets.summary = "Sets which levels Export writes (`targets`: \"pc\", \"quest\", or both) and the stock Quest level the headset pack "
                      "replaces (`headset_level`; empty = the map's own name), and the Quest game the pack is made for (`runtime`: \"stock\" or "
                      "\"nevr\"), as the Quest report's settings do. Saved with the project. Returns the targets, headset_level, "
                      "headset_test_pack and runtime.";
    targets.schema_json = R"({"type":"object","properties":{"targets":{"type":"array","items":{"type":"string"}},"headset_level":{"type":"string"},"headset_test_pack":{"type":"boolean"},"runtime":{"type":"string","enum":["stock","nevr"]}}})";
    targets.examples = {R"({"op":"quest.targets.set","targets":["pc","quest"],"headset_level":""})"};
    targets.undoable = false;
    targets.batchable = false;
    targets.run = run_targets_set;
    register_op(std::move(targets));

    ReadKindDef report;
    report.kind = "quest_report";
    report.signature = "quest_report {}";
    report.summary = "The last Quest export's conversion report, as the Quest report window shows it: summary, counts, hard_stops, and entries "
                     "(id, group, rule, severity, family, subject, actor hex, text, reason, go_to, fixes [{choice, label, hint, needs?}]), "
                     "plus the export targets, headset_level, headset_test_pack and runtime, and `preflight`: every \"Before export\" line of the open map "
                     "(code, severity, message, hint, nodeids hex), present before any export (null until the cost meter has measured). "
                     "quest.fix applies a fix by entry id and choice.";
    report.main_thread = true;
    report.run = read_quest_report;
    register_read_kind(std::move(report));
    return true;
}();

}  // namespace
}  // namespace echo::agent

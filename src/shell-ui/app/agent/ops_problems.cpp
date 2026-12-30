// ec_read problems (W3-PROBLEMS): the Problems list as the panels show it. The preflight findings for Play or Export
// plus the import, export and bake jobs' reported issues, in the shared wording, grouped blocking, warning, note,
// with each row's one-click fix id (validate.fix applies it) and the catalogue's navigation fixes attached.
#include <array>
#include <string>
#include <vector>

#include <echo/document-model/document.hpp>
#include <ui/fix_catalog.hpp>

#include "content.hpp"
#include "op_registry.hpp"
#include "row_source.hpp"

namespace echo::agent {
namespace {

const char* group_of(Severity s) {
    switch (s) {
        case Severity::Blocking: return "blocking";
        case Severity::Warning: return "warning";
        default: return "note";
    }
}

Json row_json(const ui::PreflightFinding& f, const model::Document& doc) {
    Json row = Json::object();
    row.set("severity", group_of(f.severity));
    row.set("code", f.code);
    row.set("message", f.message);
    if (!f.hint.empty()) row.set("hint", f.hint);
    if (!f.details.empty()) {
        Json details = Json::array();
        for (const std::string& line : f.details) details.push(line);
        row.set("details", std::move(details));
    }
    if (!f.go_to.empty()) row.set("go_to", f.go_to);
    if (!f.graph.empty()) row.set("graph", f.graph);
    if (f.node != 0) row.set("node", static_cast<u64>(f.node));
    Json ids = Json::array();
    for (ActorId id : f.actors) {
        if (const model::Actor* a = model::find_actor(doc, id)) ids.push(handle_of(*a));
    }
    if (ids.size() > 0) row.set("ids", std::move(ids));
    else if (!f.actors.empty()) row.set("gone", true);
    if (f.fix != ui::PreflightFix::None) {
        row.set("fix", std::string(ui::preflight_fix_id(f.fix)));
        row.set("fix_safe", ui::fix_is_safe(f.fix) && !ui::is_navigation_fix(f.fix));
        if (!f.fix_label.empty()) row.set("fix_label", f.fix_label);
    }
    if (f.alt_fix != ui::PreflightFix::None) row.set("alt_fix", std::string(ui::preflight_fix_id(f.alt_fix)));
    if (f.acknowledge) row.set("acknowledge", true);
    return row;
}

}  // namespace

std::vector<ui::PreflightFinding> problem_rows(const ui::EditorController& c, ui::PreflightIntent intent) {
    return ui::problem_list(preflight_findings(c, intent), c.issues(), c.document());
}

namespace {

Result<std::string> read_problems(const ReadContext& rc, const Json& args) {
    const ui::EditorController& c = *rc.shell;
    if (!c.session().is_open()) return Result<std::string>(std::vector<Diagnostic>{agent_error("E_NO_LEVEL", "No level is open")});
    const std::string intent = args["intent"].is_string() ? args["intent"].as_string() : "play";
    if (intent != "play" && intent != "export") {
        return Result<std::string>(std::vector<Diagnostic>{agent_error("E_ARGS", "problems: intent is play or export")});
    }
    const ui::PreflightIntent want = intent == "play" ? ui::PreflightIntent::Play : ui::PreflightIntent::Export;
    const model::Document&    doc = c.document();
    const std::vector<ui::PreflightFinding> rows = problem_rows(c, want);
    const std::array<std::size_t, 3> counts = ui::problem_counts(rows);
    Json list = Json::array();
    for (const ui::PreflightFinding& f : rows) list.push(row_json(f, doc));
    Json out = Json::object();
    out.set("intent", intent);
    out.set("blocking", static_cast<u64>(counts[static_cast<std::size_t>(Severity::Blocking)]));
    out.set("warnings", static_cast<u64>(counts[static_cast<std::size_t>(Severity::Warning)]));
    out.set("notes", static_cast<u64>(counts[static_cast<std::size_t>(Severity::Info)]));
    out.set("stops_start", ui::start_stops(rows));
    out.set("problems", std::move(list));
    return out.dump();
}

const bool registered = [] {
    ReadKindDef problems;
    problems.kind        = "problems";
    problems.signature   = "problems {intent?:play|export}";
    problems.summary     = "The problems as Check map shows them: every preflight finding plus the import, export and bake reports, "
                           "grouped blocking, warning, note, each with its objects and one-click fix id (validate.fix applies it); "
                           "stops_start says whether Play or Export would stop to ask.";
    problems.examples    = {R"({"k":"problems","intent":"export"})"};
    problems.main_thread = true;
    problems.run         = read_problems;
    register_read_kind(std::move(problems));
    return true;
}();

}  // namespace
}  // namespace echo::agent

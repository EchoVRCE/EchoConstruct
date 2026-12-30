#include "producer_context.hpp"

#include <echo/foundation/app_data.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/finding_producers.hpp>
#include <ui/session.hpp>

#include <cstdio>
#include <optional>

#include "agent/script_graphs.hpp"
#include "play_panel.hpp"
#include "selftest_registry.hpp"
#include "shell.hpp"

namespace echo::shell {
namespace {

// The one Shell the source reads; set once at start, never cleared (the shell outlives every validate() caller).
Shell* g_shell = nullptr;

void fill_context(const ui::EditorController& c, ui::ProducerContext& context) {
    static const std::filesystem::path default_extract_root = app_data_root() / L"corpus";
    context.graphs = g_shell->session().graphs().get();
    context.events = &agent::level_events(c);
    context.install_root = game_folder();
    context.extract_root = g_shell->settings.extract_root.empty() ? default_extract_root : g_shell->settings.extract_root;
    context.corpus = g_shell->session().corpus();
}

ui::ProducerContext shell_context(const ui::EditorController& c) {
    ui::ProducerContext context;
    if (g_shell != nullptr) fill_context(c, context);
    return context;
}

// EVIDENCE.UNCHECKED: one Info per use of a feature not tested in game yet, on Play and Export alike. Without the
// shell (a path that never installed it) records still count, with every named graph taken as existing.
void evidence_findings(const ui::ProducerInput& in, std::vector<ui::PreflightFinding>& add) {
    for (ui::evidence::GateProblem& problem : ui::evidence::gate_problems()) {
        ui::PreflightFinding& f = add.emplace_back();
        f.severity = Severity::Warning;
        f.code = std::move(problem.code);
        f.message = std::move(problem.message);
        f.hint = std::move(problem.hint);
    }
    std::optional<model::mode::ModeSpec> spec;
    if (g_shell != nullptr) spec = g_shell->controller.mode();
    for (ui::evidence::GateUse& use : ui::evidence::unchecked_uses(in.doc, in.context.graphs, spec ? &*spec : nullptr)) {
        ui::PreflightFinding& f = add.emplace_back();
        f.severity = Severity::Info;
        f.code = "EVIDENCE.UNCHECKED";
        f.message = use.what + " (" + ui::evidence::gate_title(use.gate) + "): " + std::string(ui::evidence::kNotTestedNote) + ".";
        f.hint = "Try it in a private match before you share the map.";
        f.actors = std::move(use.actors);
    }
}

u64 evidence_inputs(const ui::ProducerContext&) { return ui::evidence::generation(); }

// Here, not in the library: a registration alone in a src/shell-ui/*.cpp file is dropped by the linker.
const ui::FindingProducerRegistration g_evidence_producer{"evidence", evidence_findings, evidence_inputs};

}  // namespace

void install_producer_context(Shell& s) {
    g_shell = &s;
    ui::set_producer_context_source(shell_context);
}

const ui::ProducerContext& current_producer_context(const ui::EditorController& c) {
    static ui::ProducerContext context;
    if (g_shell != nullptr) fill_context(c, context);
    return context;
}

const ui::EditorController* producer_controller() { return g_shell != nullptr ? &g_shell->controller : nullptr; }

}  // namespace echo::shell

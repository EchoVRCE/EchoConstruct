#include <cstdio>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

#include <echo/persistence/mode_checklist.hpp>
#include <ui/controller.hpp>
#include <ui/finding_producers.hpp>
#include <ui/fix_registry.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/object_needs.hpp>

#include "component_suggestions.hpp"
#include "object_templates.hpp"
#include <chrono>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <imgui.h>
#include <imgui_internal.h>
#ifdef IMGUI_ENABLE_TEST_ENGINE   // a release build has no test hooks
#include <imgui_test_hooks.h>
#endif
#include "selftest_registry.hpp"
#include "shell.hpp"
#include "validation_panel.hpp"

namespace echo::shell {
// needs_wiring.cpp: the registry loaded and its census kept in step with object_kinds(); the load refusals; and the
// NeedContext every consumer builds, so Problems, the agent and the Inspector evaluate with the same inputs.
void refresh_needs();
std::span<const Diagnostic> needs_load_errors();
ui::needs::NeedContext needs_context(const model::Document&, const ui::ProducerContext&,
                                     std::span<const ui::PreflightFinding> existing, const ui::ActorFindingIndex*);
}  // namespace echo::shell

namespace echo::shell {
namespace {

namespace needs = ui::needs;

std::vector<Diagnostic> g_load_errors;
u64 g_census_seen = 0;

const persist::ModeChecklist* checklist() {
    static const Result<persist::ModeChecklist> loaded = persist::load_mode_checklist(ui::EditorController::kits_directory());
    return loaded.has_value() ? &loaded.value() : nullptr;
}

void load_once() {
    static std::once_flag once;
    std::call_once(once, [] {
        // data/kits sits beside data/objects, so the kits folder's parent is the data folder.
        Result<needs::NeedsRegistry> loaded = needs::NeedsRegistry::load(ui::EditorController::data_folder_with("objects"));
        if (loaded.has_value()) {
            needs::editor_registry() = std::move(loaded.value());
            return;
        }
        for (const Diagnostic& d : loaded.diagnostics()) {
            g_load_errors.push_back(d);
            std::fprintf(stderr, "object needs: %s: %s\n", d.code.c_str(), d.message.c_str());
        }
    });
}

needs::NeedsCensus census_of(std::span<const ObjectKind> kinds, u64 generation) {
    needs::NeedsCensus census;
    census.generation = generation;
    for (const ObjectKind& kind : kinds) {
        if (kind.curated) census.priority.push_back(kind.system);
        needs::KindRequired row{kind.system, kind.name, {}};
        for (const ComponentNeed& need : kind.required) row.components.emplace_back(need.system, need.name);
        census.kinds.push_back(std::move(row));
    }
    return census;
}

void produce(const ui::ProducerInput& in, std::vector<ui::PreflightFinding>& add) {
    const bool begun = in.pieces != nullptr && in.pieces->kept != nullptr;
    for (const Diagnostic& d : begun ? std::span<const Diagnostic>{} : std::span<const Diagnostic>(g_load_errors)) {
        ui::PreflightFinding f;
        f.severity = Severity::Warning;
        f.code = d.code;
        f.message = "Object needs are not checked: " + d.message;
        add.push_back(std::move(f));
    }
    needs::level_findings(needs::editor_registry(), needs_context(in.doc, in.context, in.existing, &in.by_actor), add, in.pieces);
}

Status fix_need(ui::EditorController& c, const ui::PreflightFinding& f) {
    return needs::apply_need_fix_by_code(c, f.code, f.actors, std::nullopt, true);
}

const ui::FindingProducerRegistration kProducer{"needs", produce, [](const ui::ProducerContext&) {
    refresh_needs();
    return needs::editor_registry().generation();
}};
const ui::FixHandlerRegistration kFixHandler{ui::PreflightFix::NeedFix, fix_need, ui::FixSafety::Safe};
const bool kMissingParts = (ui::EditorController::set_missing_parts([](const model::Actor& actor) {
    refresh_needs();
    return game_ships_like(actor) ? std::vector<CsNameHash>{} : needs::missing_parts(needs::editor_registry(), actor);
}), true);

}  // namespace

void refresh_needs() {
    load_once();
    if (stock_census_state() != CensusState::Ready) return;
    const u64 generation = stock_census_generation();
    if (generation == g_census_seen) return;
    g_census_seen = generation;
    needs::editor_registry().set_census(census_of(object_kinds(), generation));
}

std::span<const Diagnostic> needs_load_errors() {
    load_once();
    return g_load_errors;
}

const ui::EditorController* producer_controller();   // producer_context.cpp

ui::needs::NeedContext needs_context(const model::Document& doc, const ui::ProducerContext& session,
                                     std::span<const ui::PreflightFinding> existing, const ui::ActorFindingIndex* by_actor) {
    // Roles count the level's carried CR rows as the validator's mode census does (a disc held only as a carried row).
    const ui::EditorController* c = producer_controller();
    const std::span<const kits::CarriedSourceRow> carried = c != nullptr ? c->carried_rows() : std::span<const kits::CarriedSourceRow>{};
    ui::needs::NeedContext context{doc,     session, existing, by_actor, checklist(), carried, ui::gamemode::mode_starter_library(),
                                   c != nullptr ? &c->session().names() : nullptr, stock_census_state() == CensusState::Working, game_ships_like};
    if (c != nullptr && &c->document() == &doc) context.content = c->content_stamp();
    return context;
}

}  // namespace echo::shell

namespace echo::agent {
void set_needs_hooks(void (*refresh)(), std::span<const Diagnostic> (*load_errors)(),
                     ui::needs::NeedContext (*context)(const model::Document&, const ui::ProducerContext&,
                                                       std::span<const ui::PreflightFinding>, const ui::ActorFindingIndex*));   // ops_needs.cpp
}  // namespace echo::agent

namespace echo::shell {
namespace {
const bool kAgentNeedsHooks = (agent::set_needs_hooks(refresh_needs, needs_load_errors, needs_context), true);
}  // namespace
}  // namespace echo::shell

// --selftest-fw-needs (FW 6.3, FW-NEEDS's GUI column): open Problems, click an OBJ.NEED row's one-click fix, and see
// the need Met. The row is narrowed to by typing its message into the Problems search, so its fix button is the
// only one drawn with that label; both controls are found by the labels ImGui reports through the test hooks and
// clicked at their drawn rectangles, as a user would.
namespace echo::shell {
namespace {

#ifdef IMGUI_ENABLE_TEST_ENGINE

#endif

}  // namespace
}  // namespace echo::shell

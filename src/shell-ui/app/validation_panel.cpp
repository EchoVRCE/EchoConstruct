#include "validation_panel.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <string>

#include <echo/scripting/build.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <ui/fix_catalog.hpp>
#include <ui/stock_lift_service.hpp>
#include <ui/vis_rooms.hpp>

#include "bake_ui.hpp"
#include "commands.hpp"
#include "component_suggestions.hpp"
#include "frame_hooks.hpp"
#include "object_templates.hpp"
#include "graph_panel.hpp"
#include "map_mistakes_ui.hpp"
#include "panels.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_mode.hpp"
#include "producer_context.hpp"
#include "ui_test_hooks.hpp"
#include "viewport_tools.hpp"
#include <ui/finding_producers.hpp>

namespace echo::shell {
namespace {

// What the findings depend on; a rerun is due when it moves.
struct Inputs {
    u64         document{}, content{};
    const void* store{};
    std::size_t publishes{}, side_edits{}, level_issues{}, level_errors{};
    u64         graphs{}, census{}, lifts{}, open_pairs{}, shipped_pvs{};
    u64         producers{};   // FW: producers_generation(current_producer_context(c))
    int         badge{-1};
    bool        operator==(const Inputs&) const = default;
};

struct Cache {
    bool                              valid{};
    bool                              answered{};   // `findings` are the open map's, if maybe older than the last edit
    u64                               used{};   // the LRU stamp
    ui::PreflightIntent               intent{};
    std::string                       map_name;
    Inputs                            built;    // what `findings` were computed from
    Inputs                            seen;     // what the last poll saw
    ui::RecheckSchedule               schedule;
    u64                               edited_ms{};      // the last edit
    bool                              due{};
    std::optional<ui::PreflightRun>   run;              // a check under way, over the inputs `seen`
    u64                               stepped{};        // the frame of its last step
    std::vector<ui::PreflightFinding> findings;
};
// One slot per (intent, map name) the frame asks for: the Issues panel, Getting started and the Play gate each keep
// theirs, so no two of them rebuild each other's findings on an idle frame.
std::array<Cache, 3> g_slots;
u64                  g_used = 0;
std::size_t          g_rebuilds = 0;
bool                 g_one_slot = false;   // --issues-mutant one-slot-cache

struct Gate {
    bool                  pending{};
    bool                  open_requested{};
    ui::PreflightIntent   intent{};
    std::string           map_name;
    std::function<void()> resume;
};
Gate               g_gate;
ui::PreflightGate  g_hold;
std::string        g_publish_mutant;

ui::PreflightIntent intent_of(ui::JobKind kind) {
    return kind == ui::JobKind::Play ? ui::PreflightIntent::Play : ui::PreflightIntent::Export;
}

}  // namespace

std::optional<ui::MissingComponents> census_missing(const model::Actor& actor) {
    std::optional<ui::MissingComponents> missing = ui::missing_by_kinds(actor, census_check_kinds());
    if (missing && !missing->systems.empty() && game_ships_like(actor)) return std::nullopt;
    return missing;
}

namespace {

ImU32 severity_colour(Severity s) {
    switch (s) {
        case Severity::Blocking: return tok::error;
        case Severity::Warning: return tok::warn;
        case Severity::Info: return tok::info;
    }
    return tok::text;
}

const char* severity_icon(Severity s) {
    switch (s) {
        case Severity::Blocking: return ICON_LC_CIRCLE_X;
        case Severity::Warning: return ICON_LC_TRIANGLE_ALERT;
        case Severity::Info: return ICON_LC_INFO;
    }
    return ICON_LC_INFO;
}

void show_me(Shell& s, const ui::PreflightFinding& f) {
    if (f.actors.empty()) return;
    s.controller.select(f.actors, ui::SelectMode::Replace);
    frame_selection(s);
}

constexpr u64 kEditSettleMs = 1000;   // nothing waits for the whole map's findings after an edit

ui::PreflightRun start_check(Shell& s, const script::GraphStore* graphs, ui::PreflightIntent intent, std::string_view map_name, bool wait) {
    ui::MissingComponentsOf census;
    if (stock_census_state() == CensusState::Ready) census = census_missing;
    const std::span<const ActorId> unbaked = unbaked_imports(s);
    return ui::PreflightRun(s.controller, graphs, intent, std::string(map_name), bake_issues(s), std::move(census),
                            {unbaked.begin(), unbaked.end()}, wait);
}

// A drag in progress: the gizmo previews, an Inspector slider writes every frame. The findings wait for its end.
bool editing_gesture(const Shell& s) {
    if (s.controller.previewing()) return true;
    if (ImGui::GetCurrentContext() == nullptr) return false;
    return ImGui::IsAnyItemActive() || ImGui::IsMouseDown(ImGuiMouseButton_Left) || ImGui::IsMouseDown(ImGuiMouseButton_Right)
           || ImGui::IsMouseDown(ImGuiMouseButton_Middle);
}

}  // namespace

const std::vector<ui::PreflightFinding>& preflight_findings(Shell& s, ui::PreflightIntent intent, std::string_view map_name, bool force) {
    static const std::vector<ui::PreflightFinding> none;
    if (!s.session().is_open()) {
        g_slots = {};
        return none;
    }
    refresh_stock_census(s);
    const ui::EditorController& c = s.controller;
    const script::GraphStore* graphs = s.session().graphs().get();
    if (force) finish_map_mistakes(c);
    Inputs now;
    now.document = c.document_generation();
    now.content = c.content_revision();
    now.store = graphs;
    now.publishes = c.counters().publishes;
    now.side_edits = c.counters().side_edits;
    now.level_issues = c.validation().issues().size();
    now.level_errors = c.validation().errors();
    now.graphs = graphs ? graphs->revision() : 0;
    now.census = stock_census_generation();
    now.lifts = ui::stock_lift_generation();
    now.open_pairs = ui::open_pairs_generation();
    now.shipped_pvs = ui::shipped_pvs_generation();
    now.producers = ui::producers_generation(current_producer_context(c));
    now.badge = s.bake ? static_cast<int>(s.bake->status().badge) : -1;
    Cache* const first = g_slots.data();
    Cache* const last = first + (g_one_slot ? 1 : g_slots.size());
    Cache* slot = std::find_if(first, last, [&](const Cache& kept) {
        return kept.used != 0 && kept.intent == intent && kept.map_name == map_name && kept.seen.document == now.document;
    });
    if (slot == last) {
        slot = std::ranges::min_element(first, last, {}, &Cache::used);
        *slot = Cache{};
        slot->intent = intent;
        slot->map_name = map_name;
        ++g_rebuilds;   // rows made from what the slot held are gone
    }
    slot->used = ++g_used;
    ui::RecheckPoll poll;
    poll.changed = now != slot->seen;
    poll.stale = now != slot->built;
    poll.gesture = editing_gesture(s);
    poll.frame = ImGui::GetCurrentContext() ? static_cast<u64>(ImGui::GetFrameCount()) : 0;
    // The whole check at once is a freeze right after opening: the first one runs in steps, unanswered meanwhile.
    const bool first_look = !slot->answered && !force && poll.frame != 0;
    poll.force = force || (!slot->valid && !first_look);
    poll.now_ms = static_cast<u64>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    if (poll.changed) {
        slot->run.reset();
        if (now.publishes != slot->seen.publishes) slot->edited_ms = poll.now_ms;
    }
    slot->seen = now;
    if (slot->schedule.should_run(poll) || first_look) slot->due = true;
    if (!poll.stale || poll.gesture) slot->due = false;
    const bool at_once = poll.force || poll.frame == 0;
    if (!at_once) {
        if (!slot->run && slot->due && (first_look || poll.now_ms - slot->edited_ms >= kEditSettleMs)) {
            slot->run.emplace(start_check(s, graphs, intent, map_name, false));
            slot->due = false;
        }
        if (!slot->run || poll.gesture || slot->stepped == poll.frame) return slot->findings;
        slot->stepped = poll.frame;
        if (!slot->run->step()) return slot->findings;
    } else {
        if (!poll.force && !slot->due) return slot->findings;
        slot->run.emplace(start_check(s, graphs, intent, map_name, force));
        while (!slot->run->step()) {
        }
    }
    slot->findings = slot->run->take();
    slot->run.reset();
    slot->due = false;
    slot->valid = true;
    // The parts that workers look at move `now` when they are done, and the check runs once more with them.
    slot->answered = slot->answered || at_once || (map_mistakes_known(c) && ui::shipped_pvs_known(c));
    slot->built = now;
    ++g_rebuilds;
    return slot->findings;
}

bool preflight_answered(const Shell& s, ui::PreflightIntent intent, std::string_view map_name) {
    return std::ranges::any_of(g_slots, [&](const Cache& kept) {
        return kept.answered && kept.intent == intent && kept.map_name == map_name && kept.seen.document == s.controller.document_generation();
    });
}

std::size_t preflight_rebuilds() { return g_rebuilds; }

Status apply_preflight_fix(Shell& s, const ui::PreflightFinding& f) {
    if (!ui::is_navigation_fix(f.fix)) {
        for (Cache& slot : g_slots) slot.valid = false;
    }
    clear_problem_navigation();   // one an agent's validate.fix left behind is not this click's
    Status done = ui::apply_fix(s.controller, f, viewport_centre_surface(s));
    run_problem_navigation(s);
    return done;
}

std::size_t apply_safe_fixes(Shell& s, std::vector<ui::PreflightFinding> findings) {
    ui::BatchScope batch(s.controller, "Fix all safe", false);
    std::size_t applied = 0;
    bool spawns_added = false;
    std::vector<std::string> kits_restored;
    for (const ui::PreflightFinding& f : findings) {
        if (!ui::fix_is_safe(f.fix) || ui::is_navigation_fix(f.fix) || f.severity == Severity::Info) continue;
        if (f.fix == ui::PreflightFix::AddSpawns) {
            if (spawns_added) continue;
            spawns_added = true;
        }
        if (f.fix == ui::PreflightFix::RestoreKit) {
            if (std::ranges::find(kits_restored, f.kit) != kits_restored.end()) continue;
            kits_restored.push_back(f.kit);
        }
        const Status done = apply_preflight_fix(s, f);
        if (!done.ok()) log(s, LogLevel::Warning, done.diagnostics().front().message);
        if (done.ok()) ++applied;
    }
    batch.commit();
    return applied;
}

bool new_frame_gate_stops(std::span<const ui::PreflightFinding> findings) {
    if (g_publish_mutant == "gate-on-warn") {
        ui::PreflightGate classic;
        return classic.holds(findings) || std::ranges::any_of(findings, ui::blocks);
    }
    return ui::start_stops(findings);
}

const std::string& publish_mutant() { return g_publish_mutant; }

bool preflight_holds(Shell& s, ui::JobKind kind, std::string_view map_name, std::function<void()> resume) {
    const std::vector<ui::PreflightFinding>& findings = preflight_findings(s, intent_of(kind), map_name, true);
    // Blocking findings open the gate with their reasons and fixes; its Continue stays off until they are gone.
    const bool blocked = std::ranges::any_of(findings, ui::blocks);
    const bool held = g_hold.holds(findings);   // always asked, so an "anyway" pass is spent on this start
    if (!blocked && !(held && new_frame_gate_stops(findings))) {
        const auto warnings = std::ranges::count_if(findings, [](const ui::PreflightFinding& f) { return f.severity == Severity::Warning; });
        if (warnings > 0) {
            char text[96];
            std::snprintf(text, sizeof text, "%s with %d warning%s", kind == ui::JobKind::Play ? "Played" : "Exported",
                          static_cast<int>(warnings), warnings == 1 ? "" : "s");
            toast(s, LogLevel::Warning, text, {"Open Problems", [](Shell&) { open_problems_panel(); }});
        }
        return false;
    }
    g_gate = {true, true, intent_of(kind), std::string(map_name), std::move(resume)};
    return true;
}

void draw_preflight_gate(Shell& s) {
    if (!g_gate.pending) return;
    constexpr const char* kId = "Before you go###preflight_gate";
    if (g_gate.open_requested) {
        ImGui::OpenPopup(kId);
        g_gate.open_requested = false;
    }
    ECHO_TEST_OPEN(kId);
    if (!kit::BeginPopupModal(kit::label(kId), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        if (!ImGui::IsPopupOpen(kId)) g_gate = {};
        return;
    }
    const std::vector<ui::PreflightFinding>& findings = preflight_findings(s, g_gate.intent, g_gate.map_name, false);
    const bool blocked = std::ranges::any_of(findings, ui::blocks);
    const bool warned = std::ranges::any_of(findings, [](const ui::PreflightFinding& f) { return f.severity == Severity::Warning; });
    const bool play = g_gate.intent == ui::PreflightIntent::Play;
    kit::TextUnformatted(kit::text(blocked ? (play ? "Play can't start until these are fixed:" : "Export can't start until these are fixed:")
                                   : (play ? "Before Play:" : "Before Export:")));
    const std::vector<const ui::PreflightFinding*> rows = ui::gate_rows(findings, 12);
    std::optional<std::pair<std::string, u32>> open_graph;   // the start is cancelled and the graph opens at the node
    std::optional<ui::PreflightFinding>         fix;          // applied after the rows, which it makes stale
    ImGui::PushTextWrapPos(px(560));
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const ui::PreflightFinding* f = rows[i];
        ImGui::PushStyleColor(ImGuiCol_Text, severity_colour(f->severity));
        kit::TextWrapped(kit::format("%s %s", severity_icon(f->severity), f->message.c_str()));
        ImGui::PopStyleColor();
        if (!f->hint.empty()) kit::TextDisabled(kit::format("%s", f->hint.c_str()));
        ImGui::PushID(static_cast<int>(i));
        bool first = true;
        const auto next = [&first] {
            if (!first) ImGui::SameLine();
            first = false;
        };
        if (f->fix != ui::PreflightFix::None) {
            next();
            const std::string label = !f->fix_label.empty() ? f->fix_label : ui_text_or("fix." + std::string(ui::preflight_fix_id(f->fix)), "Fix");
            if (kit::Button(ui::shown_text(label.c_str()), kit::Kind::Primary, kit::Size::Sm, "issues.fix")) fix = *f;
        }
        if (!f->actors.empty() && f->fix != ui::PreflightFix::SelectAndFrame) {
            next();
            if (kit::Button("Show me", kit::Kind::Tertiary, kit::Size::Sm, "issues.show_me")) show_me(s, *f);
        }
        if (!f->graph.empty() && f->fix != ui::PreflightFix::OpenGraphNode) {
            next();
            if (kit::Button("Open graph", kit::Kind::Tertiary, kit::Size::Sm, "issues.open_graph")) open_graph.emplace(f->graph, f->node);
        }
        ImGui::PopID();
    }
    ImGui::PopTextWrapPos();
    const auto listed = std::ranges::count_if(findings, [](const ui::PreflightFinding& f) { return f.severity != Severity::Info; });
    if (static_cast<std::size_t>(listed) > rows.size()) kit::TextDisabled("...and more in Problems.");
    const bool acknowledge = std::ranges::any_of(findings, &ui::PreflightFinding::acknowledge);
    std::function<void()> resume;
    const bool safe_fix = std::ranges::any_of(findings, [](const ui::PreflightFinding& f) {
        return f.fix != ui::PreflightFix::None && ui::fix_is_safe(f.fix);
    });
    if (safe_fix) {
        if (kit::Button("Fix all safe")) apply_safe_fixes(s, findings);
        ImGui::SameLine();
    }
    const char* go = !acknowledge ? (warned ? "Continue anyway" : "Continue")
                     : play       ? "Play anyway"
                                  : "Export anyway";
    if (kit::Button(ui::shown_text(go), kit::Kind::Primary, kit::Size::Md, nullptr, ui::shown_text(blocked ? "Fix the problems above first" : nullptr))) {
        resume = std::move(g_gate.resume);
        g_gate = {};
        g_hold.pass();
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    const bool open_checks = kit::Button("Open Problems");
    ImGui::SameLine();
    const bool leaves = fix && ui::is_navigation_fix(fix->fix);   // a trip to the problem cancels this start, as Open graph does
    if (kit::Button("Cancel") || open_graph || open_checks || leaves) {
        g_gate = {};
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
    if (fix) {
        const Status done = apply_preflight_fix(s, *fix);
        if (!done.ok()) log(s, LogLevel::Warning, done.diagnostics().front().message);
    }
    if (open_checks) open_problems_panel();
    if (open_graph) graph_panel_focus(open_graph->first, open_graph->second);
    if (resume) resume();
}

}  // namespace echo::shell

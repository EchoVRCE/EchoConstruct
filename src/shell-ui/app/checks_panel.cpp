#include "checks_panel.hpp"

#include <ctime>
#include <string>
#include <vector>

#include "alloc_counter.hpp"
#include "panels.hpp"
#include "play_panel.hpp"
#include "quest_report_panel.hpp"
#include "ui_frame_probe.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_mode.hpp"
#include "validation_panel.hpp"

namespace echo::shell {

void draw_release_checklist(Shell&, std::size_t blocking);   // release_checklist.cpp

namespace {

IssueList g_checks;   // its own filter and layout; the intent is the shared problems_intent()

std::size_t g_seen_rebuild = ~std::size_t{};
char        g_checked_at[16]{};   // "Last checked 14:05": the local time the findings were last rebuilt

bool                   g_counting = false;
checks_probe::Counters g_counters;

void note_checked() {
    if (preflight_rebuilds() == g_seen_rebuild) return;
    g_seen_rebuild = preflight_rebuilds();
    const std::time_t now = std::time(nullptr);
    std::tm           local{};
    if (localtime_s(&local, &now) == 0) std::strftime(g_checked_at, sizeof g_checked_at, "%H:%M", &local);
}

const char* intent_name() { return problems_intent() == ui::PreflightIntent::Play ? "Play" : "Export"; }

IssueList& checks_list(Shell& s) {
    g_checks.intent = problems_intent();
    prepare_issue_list(s, g_checks);
    return g_checks;
}

void draw_checks_body(Shell& s) {
    if (!s.session().is_open()) {
        kit::EmptyState(ICON_LC_LIST_CHECKS, ui::shown_text(ui_text("checks.no_level")), nullptr);
        return;
    }
    checks_list(s);
    note_checked();
    const std::array<std::size_t, 3>& counts = g_checks.counts;   // Info, Warning, Blocking
    if (counts[2] > 0) kit::ChipF(kit::Tone::Error, "%zu to fix before %s", counts[2], intent_name());
    else kit::ChipF(kit::Tone::Ok, "Ready to %s", intent_name());
    if (counts[1] > 0) {
        ImGui::SameLine();
        kit::ChipF(kit::Tone::Warn, "%zu warning%s", counts[1], counts[1] == 1 ? "" : "s");
    }
    if (counts[0] > 0) {
        ImGui::SameLine();
        kit::ChipF(kit::Tone::Info, "%zu note%s", counts[0], counts[0] == 1 ? "" : "s");
    }
    if (publish_mutant() == "alloc") {
        const std::string spent(64, '.');
        kit::TextUnformatted(kit::text(spent.c_str()));
    }
    draw_quest_platforms_group(s);
    if (problems_intent() == ui::PreflightIntent::Export) draw_release_checklist(s, counts[2]);
    draw_problems(s, g_checks);
}

void draw_checks(Shell& s) {
    if (!g_counting) return draw_checks_body(s);
    alloc_count_begin();
    draw_checks_body(s);
    g_counters.allocations += alloc_count_end();
    ++g_counters.frames;
}

kit::Tool on_if(bool on) { return on ? kit::Tool::On : kit::Tool::Plain; }

void draw_publish_tools(Shell& s) {
    const bool  open = s.session().is_open();
    const char* no_level = open ? nullptr : ui_text("topbar.no_level");
    if (open) checks_list(s);
    const bool play = problems_intent() == ui::PreflightIntent::Play;
    if (ModeToolButton("Check for Play", ICON_LC_PLAY, "checks.for_play", on_if(play), no_level)) set_checks_intent(ui::PreflightIntent::Play);
    if (ModeToolButton("Check for Export", ICON_LC_PACKAGE, "checks.for_export", on_if(!play), no_level)) {
        set_checks_intent(ui::PreflightIntent::Export);
    }
    kit::ToolDivider();
    if (ModeToolButton("Check again", ICON_LC_REFRESH_CW, "issues.check_again", kit::Tool::Plain, no_level)) {
        preflight_findings(s, problems_intent(), export_map_name_view(s), true);
    }
    const char* no_fix = no_level != nullptr ? no_level : g_checks.safe_fixes == 0 ? ui_text("checks.no_safe_fix") : nullptr;
    if (ModeToolButton("Fix all safe", ICON_LC_WAND_SPARKLES, "checks.fix_all_safe", kit::Tool::Plain, no_fix)) {
        const std::vector<ui::PreflightFinding> findings = preflight_findings(s, problems_intent(), export_map_name_view(s), true);
        const std::size_t applied = apply_safe_fixes(s, findings);
        log(s, LogLevel::Success, "Fix all safe: " + std::to_string(applied) + " fixed (one Undo takes them back).");
    }
    if (kit::BeginToolGroup("##checks_status", true)) {
        if (open && g_checks.safe_fixes > 0) kit::ChipF(kit::Tone::Accent, "%zu safe fix%s", g_checks.safe_fixes, g_checks.safe_fixes == 1 ? "" : "es");
        if (open && g_checked_at[0] != '\0') {
            if (g_checks.safe_fixes > 0) ImGui::SameLine();
            kit::ChipF(kit::Tone::Neutral, "Last checked %s", g_checked_at);
        }
        kit::EndToolGroup();
    }
}

const PanelRegistration kChecksPanel{{
    .id = "Checks",
    .title = "Problems",
    .icon = ICON_LC_LIST_CHECKS,
    .slot = DockSlot::Right,
    .order = 0,
    .body = draw_checks,
    .modes = mode_bit(UiMode::Publish),
    .focus_in = mode_bit(UiMode::Publish),
    .frames = kNewFrame,
}};

const ModeToolbarRegistration kPublishToolbar{UiMode::Publish, draw_publish_tools};

}  // namespace

ui::PreflightIntent checks_intent() { return problems_intent(); }
void                set_checks_intent(ui::PreflightIntent intent) { set_problems_intent(intent); }

namespace checks_probe {
void count(bool on) {
    g_counting = on;
    if (on) g_counters = {};
}
Counters counters() { return g_counters; }
}  // namespace checks_probe

}  // namespace echo::shell

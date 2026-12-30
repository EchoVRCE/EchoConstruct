#include <iostream>
#include <string>

#include <imgui.h>
#include <imgui_internal.h>
#include <ui/play_preference.hpp>

#include "commands.hpp"
#include "dock_layout.hpp"
#include "level_rules_shared.hpp"
#include "level_sections.hpp"
#include "light_sections.hpp"
#include "panels.hpp"
#include "play_panel.hpp"
#include "prefs_search.hpp"
#include "rules_sections.hpp"
#include "selftest_registry.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_mode.hpp"

namespace echo::shell::level_rules {

RulesUi& rules_ui() {
    static RulesUi ui;
    return ui;
}

void dim_text(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, tok::text_dim);
    kit::TextWrapped(kit::format("%s", text));
    ImGui::PopStyleColor();
}

void row_label(const char* text, float label_w) {
    ImGui::AlignTextToFramePadding();
    kit::TextColored(to_vec4(tok::text_dim), kit::format("%s", text));
    const ImGuiWindow* window = ImGui::GetCurrentWindow();
    const float        text_end = window->DC.CursorPosPrevLine.x - window->Pos.x + window->Scroll.x;
    if (text_end + px(6) <= label_w) ImGui::SameLine(label_w);   // a longer label gets the line over its box
}

void report_status(Shell& s, const Status& status) {
    if (!status.ok()) log(s, LogLevel::Warning, status.diagnostics().front().message);
}

}  // namespace echo::shell::level_rules

namespace echo::shell {

namespace gp = model::gameplay;
using namespace level_rules;

namespace {

// What the draws since the last reset showed, for the selftest.
struct LevelPageProbe {
    int  draws{};
    bool name{};
    bool game_rules{};
    bool light{};
};
LevelPageProbe g_probe;
bool           g_mutant_rules_shown = false;   // --level-mutant rules-shown: the new layout's Level draws the rules again

void draw_game_rules(Shell& s, float label_w) {
    g_probe.game_rules = true;
    kit::SubHeading("Game mode");
    draw_mode(s, label_w);
    const gp::Gameplay& pieces = gameplay_pieces(s);
    draw_spawns(s, pieces);
    draw_pieces(s, pieces, rules_preset(s).mode);
    draw_bodies(s);
    const model::mode::ModeKind kind = draw_mode_kind(s, label_w);
    if (kind != model::mode::ModeKind::Custom) {
        kit::SubHeading("Score and time");
        kit::TextWrapped(kit::format("%s", ui_text("level_rules.score")));
        if (kind == model::mode::ModeKind::Stock) dim_text("Stock values. Choose Modified stock mode above to override them for this map.");
        kit::BeginDisabled(kind == model::mode::ModeKind::Stock, "why.mode.stock_rules");
        draw_rules(s, rules_preset(s).mode);
        kit::EndDisabled();
    }
}

void draw_light_and_fog(Shell& s, float label_w) {
    g_probe.light = true;
    draw_environment_light(s, label_w);
    draw_fog(s, label_w);
}

// Classic: Level, everything about the level and its mode on one page.
void draw_level_rules(Shell& s) {
    if (!s.session().is_open()) {
        empty_hint(ICON_LC_GOAL, ui_text("level_rules.empty"));
        return;
    }
    ++g_probe.draws;
    const float label_w = px(96);
    kit::SubHeading("Level");
    g_probe.name = true;
    draw_name(s, label_w);
    draw_parent(s, label_w);
    draw_host(s, rules_ui(), label_w);
    draw_game_rules(s, label_w);
    draw_light_and_fog(s, label_w);
    draw_backdrop(s);
    draw_engine_limits(s, label_w);
    draw_inherited(s);
}

void draw_moved_note(Shell& s) {
    kit::BeginBanner(kit::Tone::Info, ui::shown_text(ui_text("level.moved")));
    if (kit::Button("Open the Gamemode page", kit::Kind::Tertiary, kit::Size::Sm, "level.open_gamemode")) show_panel("Gamemode");
    ImGui::SameLine();
    if (kit::Button("Open Light & Bake", kit::Kind::Tertiary, kit::Size::Sm, "level.open_light")) set_ui_mode(s, UiMode::Light);
    kit::EndBanner();
}

// The new layout's Level: only what is about the level itself. The mode and its rules are on the Gamemode page,
// light and fog in Light & Bake.
void draw_level_page(Shell& s) {
    if (!s.session().is_open()) {
        empty_hint(ICON_LC_GOAL, ui_text("level.empty"));
        return;
    }
    ++g_probe.draws;
    const float label_w = px(96);
    kit::SubHeading("Name");
    g_probe.name = true;
    draw_name(s, label_w);
    draw_moved_note(s);
    kit::SubHeading("How the game loads it");
    draw_parent(s, label_w);
    draw_host(s, rules_ui(), label_w);
    if (g_mutant_rules_shown) {
        draw_game_rules(s, label_w);
        draw_light_and_fog(s, label_w);
    }
    draw_backdrop(s);
    draw_engine_limits(s, label_w);
    draw_inherited(s);
}

const PanelRegistration kLevelRulesPanel{{
    .id = "LevelRules",
    .title = "Level",
    .icon = ICON_LC_GOAL,
    .slot = DockSlot::Right,
    .order = 1,
    .body = draw_level_rules,
    .alias_of = "Level",
}};

const PanelRegistration kLevelPanel{{
    .id = "Level",
    .title = "Level",
    .icon = ICON_LC_GOAL,
    .slot = DockSlot::Right,
    .order = 1,
    .body = draw_level_page,
    .frames = kNewFrame,
}};

}  // namespace

}  // namespace echo::shell

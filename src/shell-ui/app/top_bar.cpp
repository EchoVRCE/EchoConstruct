#include <algorithm>
#include <chrono>
#include <cstdio>

#include <imgui_internal.h>

#include "commands.hpp"
#include "dock_layout.hpp"
#include "frame_hooks.hpp"
#include "job_strip.hpp"
#include "level_sections.hpp"
#include "panels.hpp"
#include "polish_probe.hpp"
#include "prefs_hooks.hpp"
#include "theme.hpp"
#include "ui_frame_probe.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_mode.hpp"

namespace echo::shell {
namespace {

bool g_slow_chrome = false;

// level_title() builds a string, so the button's label is rebuilt only when the level can have been renamed.
struct LevelLabel {
    u64         revision{~0ull};
    std::size_t path_size{~std::size_t{0}};
    char        text[192]{};
};

const char* level_label(Shell& s) {
    static LevelLabel label;
    const std::size_t path_size = s.session().project_path().native().size();
    if (label.revision != s.doc_revision || label.path_size != path_size || panel_is_open("LevelRules")) {
        std::snprintf(label.text, sizeof label.text, "%s  " ICON_LC_CHEVRON_DOWN "###level_button", level_title(s).c_str());
        label.revision = s.doc_revision;
        label.path_size = path_size;
    }
    return label.text;
}

void draw_mode_tabs(Shell& s, bool level_open) {
    const char* reason = level_open ? nullptr : ui_text("topbar.no_level");
    const UiMode mode = ui_mode(s);
    FrameProbe&  probe = frame_probe();
    kit::BeginSegmented("##modes", kit::Size::Md);
    if (kit::SegmentButton("Build", mode == UiMode::Build, ui::shown_text(command_off_reason(s, Command::ModeBuild, reason)))) set_ui_mode(s, UiMode::Build);
    probe.mode_tabs[static_cast<std::size_t>(UiMode::Build)] = ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
    quest_badge_after_item(command_info(Command::ModeBuild).text_key);
    if (kit::SegmentButton("Light & Bake", mode == UiMode::Light, ui::shown_text(command_off_reason(s, Command::ModeLight, reason)))) set_ui_mode(s, UiMode::Light);
    probe.mode_tabs[static_cast<std::size_t>(UiMode::Light)] = ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
    quest_badge_after_item(command_info(Command::ModeLight).text_key);
    if (kit::SegmentButton("Script", mode == UiMode::Script, ui::shown_text(command_off_reason(s, Command::ModeScript, reason)))) set_ui_mode(s, UiMode::Script);
    probe.mode_tabs[static_cast<std::size_t>(UiMode::Script)] = ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
    quest_badge_after_item(command_info(Command::ModeScript).text_key);
    if (kit::SegmentButton("Screens", mode == UiMode::Screens, ui::shown_text(command_off_reason(s, Command::ModeScreens, reason)))) set_ui_mode(s, UiMode::Screens);
    probe.mode_tabs[static_cast<std::size_t>(UiMode::Screens)] = ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
    quest_badge_after_item(command_info(Command::ModeScreens).text_key);
    if (kit::SegmentButton("Gamemode", mode == UiMode::Gamemode, ui::shown_text(command_off_reason(s, Command::ModeGamemode, reason)))) set_ui_mode(s, UiMode::Gamemode);
    probe.mode_tabs[static_cast<std::size_t>(UiMode::Gamemode)] = ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
    quest_badge_after_item(command_info(Command::ModeGamemode).text_key);
    if (kit::SegmentButton("Publish", mode == UiMode::Publish, ui::shown_text(command_off_reason(s, Command::ModePublish, reason)))) set_ui_mode(s, UiMode::Publish);
    probe.mode_tabs[static_cast<std::size_t>(UiMode::Publish)] = ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
    quest_badge_after_item(command_info(Command::ModePublish).text_key);
    kit::EndSegmented();
}

polish_probe::TopBar g_probe;

bool alt_down() { return ImGui::IsKeyDown(ImGuiKey_LeftAlt) || ImGui::IsKeyDown(ImGuiKey_RightAlt); }

// Only while Alt is held: any other key, button or wheel turns the press into a chord (Alt+H, Alt-orbit).
bool other_input_down() {
    const ImGuiIO& io = ImGui::GetIO();
    if (io.MouseWheel != 0.f || io.MouseWheelH != 0.f) return true;
    for (int k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_NamedKey_END; ++k) {
        const ImGuiKey key = static_cast<ImGuiKey>(k);
        if (key == ImGuiKey_LeftAlt || key == ImGuiKey_RightAlt || key == ImGuiKey_ReservedForModAlt) continue;
        if (ImGui::IsKeyDown(key)) return true;
    }
    return false;
}

// Alt pressed and released on its own opens or closes the menu, as in Windows menus. Not while typing (Alt codes),
// and not when the window lost focus with Alt held (Alt+Tab).
bool alt_tapped() {
    static bool armed = false;
    const ImGuiIO& io = ImGui::GetIO();
    if (!alt_down()) {
        const bool released = ImGui::IsKeyReleased(ImGuiKey_LeftAlt) || ImGui::IsKeyReleased(ImGuiKey_RightAlt);
        const bool tapped = released && (armed || polish_probe::g_mutant_alt_any_release) && !io.WantTextInput && !io.AppFocusLost;
        armed = false;
        return tapped;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_LeftAlt, false) || ImGui::IsKeyPressed(ImGuiKey_RightAlt, false)) armed = !io.WantTextInput;
    if (armed && (io.AppFocusLost || other_input_down())) armed = false;
    return false;
}

void draw_app_menu(Shell& s) {
    const bool tapped = alt_tapped();
    const bool was_open = g_probe.menu_open;
    if (kit::Button("Menu", kit::Kind::Tertiary, kit::Size::Md, "topbar.menu")) ImGui::OpenPopup("##app_menu");
    if (ImGui::IsKeyPressed(ImGuiKey_F10, false) || (tapped && !was_open)) ImGui::OpenPopup("##app_menu");
    g_probe.menu_open = ImGui::BeginPopup("##app_menu");
    if (g_probe.menu_open) {
        draw_main_menus(s);
        if (tapped && was_open) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

float play_buttons_width() {
    const ImGuiStyle& style = ImGui::GetStyle();
    return ImGui::CalcTextSize(ICON_LC_PACKAGE "  Export" ICON_LC_PLAY "  Play").x + style.FramePadding.x * 4.f + style.ItemSpacing.x * 2.f;
}

// "No jobs running", one job inline, or "n jobs" with every job in a popover (draw_job_strip owns the rows).
void draw_job_item(Shell& s, float right_x) {
    const float play_w = play_buttons_width();
    frame_probe().job_item_strip = false;
    if (!any_job_running(s)) {
        const char* idle = ui_text("topbar.no_jobs");
        const float at = right_x - play_w - ImGui::CalcTextSize(idle).x - px(16);
        ImGui::SameLine(0.f, px(16));
        if (ImGui::GetCursorPosX() > at) return;   // no room
        ImGui::SameLine(at);
        ImGui::AlignTextToFramePadding();
        ImGui::PushStyleColor(ImGuiCol_Text, tok::text_disabled);
        kit::TextUnformatted(kit::text(idle));
        ImGui::PopStyleColor();
        return;
    }
    ImGui::SameLine(std::max(ImGui::GetCursorPosX(), right_x - play_w - px(360)));
    draw_job_strip(s, JobStripStyle::TopBar);
    frame_probe().job_item_strip = true;
}

}  // namespace

void draw_top_bar(Shell& s) {
    if (g_slow_chrome) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1);
        while (std::chrono::steady_clock::now() < until) {}
    }
    ImGuiViewport*         vp = ImGui::GetMainViewport();
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking;
    const float            height = px(kit::size::top_bar_h);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, tok::bg_base);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(10), (height - px(kit::size::button_h)) * 0.5f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
    const bool shown = ImGui::BeginViewportSideBar("##TopBar", vp, ImGuiDir_Up, height, flags);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    frame_probe().parts = FrameProbe::TopBar;
    if (shown) {
        const bool level_open = s.session().is_open();
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(px(8), px(4)));
        kit::PushFont(kit::Font::Heading);
        ImGui::AlignTextToFramePadding();
        ImGui::PushStyleColor(ImGuiCol_Text, tok::accent);
        kit::TextUnformatted("EC");
        ImGui::PopStyleColor();
        kit::PopFont();
        ImGui::SameLine();
        draw_app_menu(s);
        ImGui::SameLine(0.f, px(16));
        draw_mode_tabs(s, level_open);
        if (level_open) {
            ImGui::SameLine(0.f, px(16));
            if (kit::Button(ui::shown_text(level_label(s)), kit::Kind::Secondary, kit::Size::Md, "topbar.level")) open_level_name(s);
            if (has_unsaved_edits(s)) {
                ImGui::SameLine();
                kit::Chip(ui::shown_text(ui_text("topbar.unsaved")), kit::Tone::Warn);
            }
        }
        // With no level open, Search still finds New map, Open and the other commands that need none.
        g_probe.search_drawn = level_open || !polish_probe::g_mutant_search_needs_level;
        const float right_x = ImGui::GetWindowContentRegionMax().x;
        if (g_probe.search_drawn) {
            ImGui::SameLine(0.f, px(16));
            const float room = right_x - play_buttons_width() - px(16) - ImGui::GetCursorPosX();
            if (!level_open) draw_command_search(s, px(220));
            else if (room >= px(120)) draw_command_search(s, std::min(px(220), room));
        }
        if (level_open) {
            draw_job_item(s, right_x);
            draw_play_buttons(s, 0.f);
        } else {
            const ImGuiStyle& style = ImGui::GetStyle();
            const float w = ImGui::CalcTextSize("User GuidePreferences").x + style.FramePadding.x * 4.f + style.ItemSpacing.x + px(24);
            ImGui::SameLine(std::max(ImGui::GetCursorPosX(), right_x - w));
            if (kit::Button("User Guide", kit::Kind::Secondary, kit::Size::Md, "topbar.guide")) show_panel_floating("Guide");
            ImGui::SameLine();
            if (kit::Button("Preferences", kit::Kind::Secondary, kit::Size::Md, "topbar.preferences")) open_preferences(s, PrefSection::Game);
        }
        ImGui::PopStyleVar();
    }
    ImGui::End();
}

}  // namespace echo::shell

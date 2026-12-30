// The Help window, beside the map: Getting started, the guide and About. The Log has a window of its own.
#include <algorithm>
#include <array>
#include <string_view>

#include <imgui.h>

#include "help_diagnostics.hpp"
#include "kit_imgui.hpp"
#include "lucide_icons.h"
#include "panels.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include <ui/shell_layout.hpp>

namespace echo::shell {

void draw_getting_started_page(Shell&);   // getting_started_panel.cpp
void draw_guide_page(Shell&);             // guide_panel.cpp

namespace {

constexpr const char* kWindow = "help";

void draw_about(Shell&) {
    kit::PushFont(kit::Font::Title);
    kit::TextUnformatted("EchoConstruct " ECHO_VERSION);
    kit::PopFont();
    kit::TextWrapped("A map editor for Echo VR.");
    kit::TextLinkOpenURL(kit::label("github.com/EchoVRCE/EchoConstruct"), "https://github.com/EchoVRCE/EchoConstruct");
    ImGui::Spacing();
    kit::TextWrapped("Maps run on EVR-Runtime by heisthecat31 and contributors, under the Apache License 2.0 with the EVR-Runtime Credit Condition.");
    kit::TextLinkOpenURL(kit::label("github.com/echo-vrce/EVR-Runtime"), "https://github.com/echo-vrce/EVR-Runtime");
}

// Links to Help > Log still lead to the Log.
void draw_log_instead(Shell& s) {
    close_window(s);
    open_tool(s, "log");
}

struct Page {
    const char* id;
    const char* title;
    const char* icon;
    void (*draw)(Shell&);
};
constexpr std::array<Page, 4> kPages{{
    {"start", "Getting started", ICON_LC_LIST_CHECKS, draw_getting_started_page},
    {"guide", "Guide", ICON_LC_BOOK_OPEN, draw_guide_page},
    {"log", "Log", ICON_LC_TERMINAL, draw_log_instead},
    {"about", "About", ICON_LC_INFO, draw_about},
}};

void draw_body(Shell& s) {
    const auto  asked = std::ranges::find_if(kPages, [](const Page& page) { return window_page() == page.id; });
    const Page& shown = asked != kPages.end() ? *asked : kPages.front();
    ImGui::BeginChild("##pages", ImVec2(px(170), 0));
    for (const Page& page : kPages) {
        if (!kit::NavItem(ui::shown_text(page.title), &shown == &page)) continue;
        if (page.draw == draw_log_instead) open_tool(s, "log");
        else set_window_page(page.id);
    }
    ImGui::EndChild();
    ImGui::SameLine(0, px(16));
    ImGui::BeginChild("##page");
    shown.draw(s);
    ImGui::EndChild();
}

void draw_footer(Shell& s) {
    if (kit::Button("Copy for a bug report", kit::Kind::Secondary, kit::Size::Md, "ux5.bug_report")) copy_diagnostics(s);
    ImGui::SameLine();
    const float room = ImGui::GetContentRegionAvail().x - kit::ButtonWidth("Done", kit::Kind::Primary);
    if (room > 0) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + room);
    if (kit::Button("Done", kit::Kind::Primary)) close_window(s);
}

const WindowRegistration     kHelpWindow({.id = kWindow, .title = "Help", .size = ImVec2(900, 600), .body = draw_body, .footer = draw_footer});
const ToolWindowRegistration kHelpTool({.id = kWindow, .title = "Help", .icon = ICON_LC_BOOK_OPEN, .group = kToolsHidden, .size = {780, 600}, .least = {460, 300}, .needs_map = false});

void open_page(Shell& s, u64 page) { open_window(s, kWindow, kPages[page].id); }

void search_rows(Shell&, std::vector<SearchRow>& rows) {
    for (std::size_t i = 0; i < kPages.size(); ++i) rows.push_back({kPages[i].icon, kPages[i].title, "Help", open_page, i});
}
const SearchSource kSearch(search_rows);

}  // namespace
}  // namespace echo::shell

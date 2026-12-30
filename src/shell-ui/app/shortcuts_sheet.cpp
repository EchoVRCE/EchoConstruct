#include "shortcuts_sheet.hpp"

#include <algorithm>
#include <iterator>
#include <vector>

#include <imgui.h>

#include "commands.hpp"
#include "panels.hpp"
#include "polish_probe.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

std::vector<SheetRow> g_rows;
bool                  g_open = false;

// In the sheet's order; a text key with no listed prefix goes under General.
constexpr ShortcutGroup kGroups[] = {
    {"menu.file.", "File"},         {"menu.edit.", "Edit"},  {"menu.view.", "View"},     {"toolbar.", "Tools"},
    {"menu.gameplay.", "Gameplay"}, {"command.", "General"}, {"menu.help.", "Help"},
};
constexpr std::size_t kGeneral = 5;

// sheet-handwritten: the list a person would have typed once and never updated (it stops at Help's keys).
bool past_handwritten_list(Command id) { return menus6_mutant("sheet-handwritten") && id > Command::Shortcuts; }

}  // namespace

std::span<const ShortcutGroup> shortcut_groups() { return kGroups; }

std::size_t shortcut_group_of(std::string_view text_key) {
    const auto found = std::ranges::find_if(kGroups, [&](const ShortcutGroup& group) { return text_key.starts_with(group.key_prefix); });
    return found != std::end(kGroups) ? static_cast<std::size_t>(found - std::begin(kGroups)) : kGeneral;
}

void rebuild_shortcut_sheet() {
    g_rows.clear();
    for (std::size_t section = 0; section < std::size(kGroups); ++section) {
        for (const CommandInfo& info : command_table()) {
            const char* keys = command_shortcut_text(info.id);
            if (keys == nullptr || keys[0] == '\0' || past_handwritten_list(info.id) || shortcut_group_of(info.text_key) != section) continue;
            g_rows.push_back({kGroups[section].name, info.icon, info.label, keys, true, info.id});
        }
    }
    for (const polish_probe::ShortcutRow& row : polish_probe::shortcut_rows()) {
        if (row.icon.empty()) g_rows.push_back({"Viewport and panels", {}, row.label, std::string(row.keys), false, {}});
    }
}

void open_shortcuts_sheet() {
    rebuild_shortcut_sheet();
    g_open = true;
}

bool shortcuts_sheet_open() { return g_open; }

void draw_shortcuts_sheet(Shell&) {
    if (!g_open) return;
    const ImGuiViewport* view = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(view->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(px(520), px(560)), ImGuiCond_Appearing);
    if (kit::Begin(kit::label(ICON_LC_KEYBOARD "  Keyboard Shortcuts###shortcuts_sheet"), &g_open, ImGuiWindowFlags_NoCollapse)
        && ImGui::BeginTable("##sheet", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        std::string_view section;
        for (const SheetRow& row : g_rows) {
            if (row.section != section) {
                section = row.section;
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                kit::SubHeading(ui::shown_text(std::string(section).c_str()));
                ImGui::TableNextColumn();
            }
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (row.icon.empty()) kit::TextUnformatted(kit::text(row.label.data(), row.label.data() + row.label.size()));
            else kit::Text(kit::format("%.*s  %.*s", int(row.icon.size()), row.icon.data(), int(row.label.size()), row.label.data()));
            ImGui::TableNextColumn();
            kit::TextDisabled(kit::format("%s", row.keys.c_str()));
        }
        ImGui::EndTable();
    }
    ImGui::End();
}

}  // namespace echo::shell

#include <algorithm>
#include <string>
#include <vector>

#include <lucide_icons.h>
#include "ui_kit.hpp"

#include "panels.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

void draw_undo_history(Shell& s) {
    if (!s.session().is_open()) {
        kit::TextDisabled("Open a level to see its undo history.");
        return;
    }
    const std::vector<ui::EditorController::HistoryStep> steps = s.controller.history_steps();
    const std::size_t done = static_cast<std::size_t>(
        std::count_if(steps.begin(), steps.end(), [](const ui::EditorController::HistoryStep& h) { return h.done; }));
    kit::TextDisabled("Click a step to undo or redo to just after it.");
    ImGui::Separator();

    std::size_t jump_to = done;
    if (kit::Selectable(kit::label(ICON_LC_HISTORY "  Start"), done == 0)) jump_to = 0;
    if (ImGui::IsItemHovered()) {
        const std::string notice = s.controller.undo_unavailable_notice();
        kit::SetTooltip(kit::format("%s", notice.empty() ? "The level as it was opened, before any step below." : (notice + ".").c_str()));
    }
    if (steps.empty()) kit::EmptyState(ICON_LC_HISTORY, "No edits yet", "Each change you make is listed here; click one to go back to it.");
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(steps.size()));
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const ui::EditorController::HistoryStep& step = steps[static_cast<std::size_t>(i)];
            if (!step.done) ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(tok::text_dim));
            const std::string row = std::string(step.agent ? ICON_LC_BOT "  " : "") + step.label + "##step" + std::to_string(i);
            if (kit::Selectable(kit::label(row.c_str()), static_cast<std::size_t>(i) + 1 == done)) jump_to = static_cast<std::size_t>(i) + 1;
            if (!step.done) ImGui::PopStyleColor();
            if (ImGui::IsItemHovered()) {
                const char* state = step.done ? "Done. Click to undo the steps after it." : "Undone. Click to redo up to it.";
                kit::SetTooltip(kit::format("%s%s", step.agent ? "Made by an AI assistant. " : "", state));
            }
        }
    }
    if (jump_to != done && !s.controller.jump_history(jump_to)) {
        log(s, LogLevel::Warning, "Undo history: a step could not be undone or redone; the history stopped at the step before it.");
    }
}

const PanelRegistration kUndoHistoryPanel{{
    .id = "undo_history",
    .title = "History",
    .icon = ICON_LC_HISTORY,
    .slot = DockSlot::Left,
    .order = 2,
    .body = draw_undo_history,
}};

}  // namespace
}  // namespace echo::shell

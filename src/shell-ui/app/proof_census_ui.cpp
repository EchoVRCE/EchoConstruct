#include <ui/proof_census.hpp>

#include <echo/scripting/build.hpp>

#include "commands.hpp"
#include "panels.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {

void draw_proof_census_status_item(const Shell& s, float right_edge) {
    const script::ToolchainReport* compiler = toolchain_report();
    ui::request_proof_census(s.settings.corpus, compiler != nullptr && compiler->state == script::ToolchainState::Ready);
    static ui::ProofCensusStatus status;
    ui::proof_census_status(status);
    if (status.text.empty()) return;
    using State = ui::ProofCensusStatus::State;
    const bool busy = status.state == State::Checking || status.state == State::Running;
    static std::string text;   // drawn every frame: reassigned in place, so it allocates only when it grows
    text.assign(busy                            ? ICON_LC_LOADER " "
                : status.state == State::Current ? ICON_LC_CIRCLE_CHECK " "
                                                 : ICON_LC_TRIANGLE_ALERT " ");
    text += status.text;
    const ImU32 colour = status.state == State::Current ? tok::text_disabled : busy ? tok::text_dim : tok::warn;
    const float width = ImGui::CalcTextSize(text.c_str()).x;
    ImGui::SameLine(right_edge - width);
    ImGui::PushStyleColor(ImGuiCol_Text, colour);
    if (kit::Selectable(kit::label(text.c_str()), false, ImGuiSelectableFlags_None, ImVec2(width, 0.f))) {
        if (busy) ui::cancel_proof_census();
        else if (status.state == State::Stopped || status.state == State::Failed) ui::restart_proof_census();
    }
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered() && !status.detail.empty()) kit::SetTooltip(kit::format("%s", status.detail.c_str()));
}

}  // namespace echo::shell

#include "light_literal_widget.hpp"

#include <imgui.h>

#include <ui/light_label.hpp>

namespace echo::shell {

std::optional<script::Literal> light_literal_widget(const char* imgui_id, const model::Document& doc, const script::AuthoredGraph& g, u32 node,
                                                    std::string_view port, LightLiteralFilter& filter) {
    const ui::LightLiteralModel model = ui::light_literal_model(doc, g, node, port, filter.text.data());
    if (model.read_only) {
        ImGui::BeginDisabled();
        ImGui::TextUnformatted(model.current.c_str());
        ImGui::EndDisabled();
        return std::nullopt;
    }
    std::optional<script::Literal> picked;
    if (ImGui::BeginCombo(imgui_id, model.current.c_str(), ImGuiComboFlags_HeightLarge)) {
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        ImGui::InputTextWithHint("##light_filter", "Filter lights", filter.text.data(), filter.text.size());
        if (model.choices.empty()) ImGui::TextDisabled("No light matches");
        for (std::size_t i = 0; i < model.choices.size(); ++i) {
            ImGui::PushID(static_cast<int>(i));
            const bool selected = model.selected == i;
            if (ImGui::Selectable(model.choices[i].label.c_str(), selected)) picked = script::Literal{script::PinType::Symbol, model.choices[i].engine_id, {}};
            if (selected) ImGui::SetItemDefaultFocus();
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    return picked;
}

}  // namespace echo::shell

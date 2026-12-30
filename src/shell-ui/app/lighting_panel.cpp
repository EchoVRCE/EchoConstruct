// The Lighting window: every light on the left; on the right what the lighting does now, its options, then the map's
// sun, sky light, fog and picture. Each part calls the function its other homes call, so two of them cannot disagree.
#include <algorithm>
#include <span>
#include <imgui.h>

#include <ui/shell_layout.hpp>

#include "alloc_counter.hpp"
#include "bake_ui.hpp"
#include "light_list_panel.hpp"
#include "light_sections.hpp"
#include "panels.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_mode.hpp"
#include "volumetric_light_ui.hpp"

namespace echo::shell {
namespace {

void dim(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, tok::text_dim);
    kit::TextWrapped(kit::format("%s", text));
    ImGui::PopStyleColor();
}

bool begin_card(const ui::UserText& id, const ui::UserText& title, const ui::UserText& icon) {
    kit::CardOpts opts;
    opts.icon = icon;
    opts.default_open = true;
    return kit::BeginCard(id, title, opts);
}

void draw_sun(Shell& s, const LightIndex& index) {
    if (!index.sun) return dim("This map has no sun. Pick a sunlight and turn on \"This is the map's sun\" in Details, Advanced.");
    const LightRow& sun = index.lights[*index.sun];
    kit::TextUnformatted(kit::text(sun.label.c_str()));
    ImGui::SameLine();
    if (kit::Button("Select the sun", kit::Kind::Secondary, kit::Size::Sm)) s.controller.select_box({}, std::span<const LightId>(&sun.id, 1), ui::SelectMode::Replace);
    dim("Its direction, colour and brightness are in Details.");
}

void draw_beams(Shell& s, const LightIndex& index) {
    kit::Text(kit::format("%zu in this map", index.volumes.size()));
    if (!index.volumes.empty()) {
        ImGui::SameLine();
        if (kit::Button("Select the first", kit::Kind::Secondary, kit::Size::Sm)) select_volumetric_light(s, index.volumes.front().row);
    }
    dim("Pick one in the list or in the map to change it in Details.");
}

void draw_cards(Shell& s) {
    const LightIndex& index = light_index(s);
    const float       label_w = px(kit::size::label_col);
    if (begin_card("lighting.bake", "Finish lighting", ICON_LC_LIGHTBULB)) {
        if (!bake_offered(s)) dim("This editor can't work out lighting.");
        else draw_lighting_work(s);
    }
    kit::EndCard();
    if (begin_card("lighting.sun", "Sun", ICON_LC_SUN)) draw_sun(s, index);
    kit::EndCard();
    if (begin_card("lighting.environment", "Sky light", ICON_LC_SUN)) draw_environment_light_body(s, label_w);
    kit::EndCard();
    if (begin_card("lighting.fog", "Fog", ICON_LC_CLOUD_FOG)) draw_fog_body(s, label_w);
    kit::EndCard();
    if (begin_card("lighting.post", "Glow and contrast", ICON_LC_APERTURE)) draw_post_process_body(s, label_w);
    kit::EndCard();
    if (begin_card("lighting.probes", "Reflections", ICON_LC_BOX)) draw_lighting_reflections(s);
    kit::EndCard();
    if (begin_card("lighting.volumes", "Light beams", ICON_LC_BOX)) draw_beams(s, index);
    kit::EndCard();
}

void draw_lighting_body(Shell& s) {
    if (!s.session().is_open()) {
        kit::EmptyState(ICON_LC_SUN, "No level open", "Open or create a level to light it.");
        return;
    }
    const ImVec2 room = ImGui::GetContentRegionAvail();
    if (room.x < px(600)) {   // docked in a narrow place: the list goes below what the window is mostly opened for
        draw_cards(s);
        if (begin_card("lighting.list", "Lights", ICON_LC_LIGHTBULB)) {
            ImGui::BeginChild("##light_list", ImVec2(0, px(260)));
            draw_light_list(s);
            ImGui::EndChild();
        }
        kit::EndCard();
        return;
    }
    ImGui::BeginChild("##light_list", ImVec2(std::clamp(room.x * 0.32f, px(220), px(340)), 0), ImGuiChildFlags_Borders);
    draw_light_list(s);
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("##light_settings", ImVec2(0, 0));
    kit::ReserveScrollbar();
    draw_cards(s);
    ImGui::EndChild();
}

void draw_lighting(Shell& s) {
    if (lighting_probe::skipping_bodies()) return;
    if (!lighting_probe::counting()) return draw_lighting_body(s);
    alloc_count_begin();
    draw_lighting_body(s);
    lighting_probe::note_body(alloc_count_end());
}

const PanelRegistration kLightingPanel{{
    .id = "Lighting",
    .title = "Lighting",
    .icon = ICON_LC_SUN,
    .slot = DockSlot::Right,
    .order = 2,
    .body = draw_lighting,
    .focus_in = mode_bit(UiMode::Light),
}};

const ToolWindowRegistration kLightingWindow{{
    .id = "lighting",
    .title = "Lighting",
    .icon = ICON_LC_SUN,
    .group = kToolsMap,
    .order = 1,
    .size = {860, 660},
    .body = draw_lighting,
}};

}  // namespace
}  // namespace echo::shell

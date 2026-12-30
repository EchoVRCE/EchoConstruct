// The Look section of Details: colour, shine and material of everything selected. Every other setting is in Materials.
#include "details_sections.hpp"

#include <algorithm>
#include <string>

#include <ui/material_api.hpp>
#include <ui/shell_layout.hpp>
#include <ui/ux6_parts.hpp>

#include "bake_ui.hpp"
#include "colour_field.hpp"
#include "look_bodies.hpp"
#include "material_editor.hpp"
#include "material_surface.hpp"
#include "panels.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

constexpr u32 kDetailsPictures = 1;   // the host number of the two preview pictures

void small_note(const std::string& text) {
    if (text.empty()) return;
    ImGui::PushStyleColor(ImGuiCol_Text, tok::text_dim);
    kit::TextWrapped(kit::format("%s", text.c_str()));
    ImGui::PopStyleColor();
}

}  // namespace

void draw_look_fields(Shell& s, const look::State& state, std::size_t i) {
    const look::Part& part = state.parts[i];
    if (!part.title.empty()) kit::SubHeading(ui::shown_text(part.title.c_str()));

    if (part.can_colour) {
        Rgb picked{};
        const FieldState colour = colour_field(kit::label("Colour"), part.colour, object_colours(), picked);
        if (colour != FieldState::Idle) look::colour_changed(s, i, colour, picked);
    }
    if (part.can_picture) look::picture_row(s, i);
    if (part.can_shine) {
        NumberEdit edit;
        slider_field(kit::label("Shine"), part.shine ? std::optional<double>(*part.shine) : std::nullopt, {.min = 0, .max = 100, .unit = "%", .decimals = 0}, edit);
        const FieldState shine = field_state();
        item_tooltip("ux2.look.shine");
        if (shine != FieldState::Idle) look::shine_changed(s, i, shine, edit);
    }
    look::material_button(s, i);
    small_note(part.note);
}

bool details_have_look(Shell& s, const DetailsTarget& target) {
    if (target.actors.empty()) return false;
    const look::State& state = look::sync(s, target.actors);
    return state.reading || !state.parts.empty();
}

std::string details_look_summary(Shell& s, const DetailsTarget& target) {
    if (target.actors.empty()) return {};
    const look::State& state = look::sync(s, target.actors);
    if (state.parts.empty()) return {};
    if (state.parts.size() > 1) return std::to_string(state.parts.size()) + " materials";
    return state.parts.front().material;
}

void draw_details_look(Shell& s, const DetailsTarget& target) {
    if (target.actors.empty()) return;
    // A copy: an edit below reads the objects again.
    const look::State state = look::sync(s, target.actors);
    ImGui::BeginGroup();
    kit::BeginDisabled(target.locked, "why.object.locked");
    if (state.reading) small_note("Reading the selected objects...");
    if (state.colouring) small_note("Colouring the texture. It shows in a moment.");
    for (std::size_t i = 0; i < state.parts.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        draw_look_fields(s, state, i);
        ImGui::PopID();
    }
    if (std::ranges::any_of(state.parts, [](const look::Part& p) { return p.alike != 0 && (p.can_colour || p.can_shine); })) {
        bool now = false;
        if (switch_field(kit::label("All that look the same"), state.all_alike, now)) look::set_all_alike(now);
        item_tooltip("ux2.look.alike");
    }
    kit::EndDisabled();
    if (kit::Button(ICON_LC_PALETTE "  Open Materials")) open_tool(s, "materials", "object");
    if (ImGui::IsItemHovered()) kit::SetTooltip("Every material of this object with all its values and textures, in a window of its own.");
    ImGui::EndGroup();
    if (ImGui::IsItemClicked() || ImGui::IsItemActive()) use_selected_materials(s);
}

void draw_material_look(Shell& s, ResourceId material) {
    static SurfaceUi surface{.unusable_last = true};
    const model::Resource* resource = model::find_resource(s.controller.document(), material);
    if (resource == nullptr) {
        small_note("That material is no longer in this map.");
        return;
    }
    if (surface.shown != material && surface.gesture) {   // a value was still being dragged on the last one
        s.controller.end_material_edit();
        surface.gesture = false;
    }
    if (surface.graph && surface.shown == material) draw_surface_pictures(s, kDetailsPictures, surface.graph->summary);
    draw_surface(s.controller, surface, material, s.content_revision, unbaked_imports(s));
    if (surface.request) run_surface_request(s, *std::exchange(surface.request, std::nullopt));
    poll_surface_jobs(s);
    if (kit::Button(ICON_LC_PALETTE "  Open in Materials")) open_material_editor(s, material);
    item_tooltip("ux2.look.paint");
}

}  // namespace echo::shell

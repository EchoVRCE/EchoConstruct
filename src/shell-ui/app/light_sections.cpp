#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <optional>
#include <string_view>
#include <vector>

#include <echo/document-model/scene_lights.hpp>
#include <ui/map_builder.hpp>
#include <ui/mesh_source.hpp>
#include <ui/post_process_edit.hpp>
#include <ui/shell_layout.hpp>

#include "level_rules_shared.hpp"
#include "light_sections.hpp"
#include "panels.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {

using namespace level_rules;

void draw_post_process(Shell&, float label_w);

namespace {

// The look's fog, findable without a fog light: the density every Volumetric fog light shares, and those lights.
float g_fog_y = -1.f;

// game_post_effects walks the actors, so it is read once per edit rather than every frame.
bool level_look_applies_in_game(Shell& s) {
    static const ui::EditorController* controller = nullptr;
    static u64  generation = ~u64{0}, revision = ~u64{0};
    static bool applies = false;
    if (controller != &s.controller || generation != s.controller.document_generation() ||
        revision != s.controller.edit_revision()) {
        controller = &s.controller;
        generation = s.controller.document_generation();
        revision = s.controller.edit_revision();
        applies = ui::game_post_effects(s.session()) == ui::PostEffects::Level;
    }
    return applies;
}

void report(Shell& s, const Status& status) {
    for (const Diagnostic& d : status.diagnostics()) log(s, d.severity == Severity::Blocking ? LogLevel::Error : LogLevel::Warning, d.message);
}

void post_value_row(Shell& s, const ui::PostField& field, f32 current, float label_w) {
    row_label(std::string(field.label).c_str(), label_w);
    ImGui::SetNextItemWidth(-FLT_MIN);
    char id[48];
    std::snprintf(id, sizeof id, "##post_%.*s", static_cast<int>(field.id.size()), field.id.data());
    NumberEdit edit;
    if (number_field(kit::label(id), current, {.min = field.min, .max = field.max, .decimals = field.whole ? 0 : 3}, edit))
        report(s, ui::set_post_value(s.controller, field.id, static_cast<f32>(edit.on(current))));
    if (ImGui::IsItemHovered() && !field.tip.empty()) kit::SetTooltip(kit::format("%.*s", static_cast<int>(field.tip.size()), field.tip.data()));
}

void post_tone_curve_row(Shell& s, const ui::PostField& field, u32 tone_type, float label_w) {
    row_label(std::string(field.label).c_str(), label_w);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9.0f);
    const std::string preview(ui::tone_curve_name(tone_type));
    if (kit::BeginCombo(kit::label("##post_tone_type"), kit::opt_text(preview.c_str()))) {
        for (u32 type = 1; type <= 3; ++type) {
            const std::string name(ui::tone_curve_name(type));
            if (kit::Selectable(kit::label(name.c_str()), type == tone_type) && type != tone_type) {
                report(s, ui::set_post_value(s.controller, field.id, static_cast<f32>(type)));
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) kit::SetTooltip(kit::format("%.*s", static_cast<int>(field.tip.size()), field.tip.data()));
}

struct FogLights {
    const ui::EditorController* controller{};
    u64                         generation{~u64{0}}, revision{~u64{0}};
    std::vector<LightId>        ids;
};

const std::vector<LightId>& fog_lights(Shell& s) {
    static FogLights found;
    if (found.controller == &s.controller && found.generation == s.controller.document_generation() && found.revision == s.controller.edit_revision()) return found.ids;
    found = {&s.controller, s.controller.document_generation(), s.controller.edit_revision(), {}};
    for (const model::SceneLight& light : s.session().document().lights) {
        if (model::read_fields(light).volumetric_fog) found.ids.push_back(light.id);
    }
    return found.ids;
}

void fog_density_field(Shell& s) {
    const model::Resource* look = s.controller.look_resource();
    const auto*            body = look == nullptr ? nullptr : std::get_if<model::PostProcessBody>(&look->body);
    render::LookConstants  constants;
    std::string            why;
    if (body == nullptr || !render::decode_look_constants(body->raw, constants, why)) {
        dim_text("This map has no fog of its own yet.");
        return;
    }
    const double shown = constants.fog.density;
    NumberEdit   edit;
    // A stock value above the range is shown, not clamped.
    if (number_field(kit::label("##fog_density"), shown, {.min = 0, .max = std::max(10.0, shown), .decimals = 3}, edit)) {
        char text[32];
        std::snprintf(text, sizeof text, "%.9g", edit.on(shown));
        ui::InspectorRow row;
        row.kind = ui::RowKind::Look;
        row.label = std::string(ui::kLookFogDensity);
        report(s, s.controller.commit_inspector_text(row, text));
    }
    item_tooltip("ux3.fog_density");
}

void post_group(Shell& s, const render::LookConstants& look, ui::PostGroup group, float label_w) {
    for (const ui::PostField& field : ui::post_fields()) {
        if (field.group != group) continue;
        if (field.id == "tone_type") {
            post_tone_curve_row(s, field, look.tone_type, label_w);
            if (look.tone_type != 1) {
                dim_text("The game uses this preset's own curve; choose Custom to shape it yourself.");
                return;
            }
            continue;
        }
        post_value_row(s, field, ui::post_value(look, field), label_w);
    }
}

}  // namespace

// The map's own environment light: what the bake's ambient sees past nearby geometry. Off: the editor's
// global law, the same on every map.
void draw_environment_light(Shell& s, float label_w) {
    kit::SubHeading("Environment light (ambient)");
    draw_environment_light_body(s, label_w);
}

void draw_environment_light_body(Shell& s, float label_w) {
    dim_text("The light that reaches every surface from all around. Finish the lighting again to see a change.");
    model::SkySettings sky = s.session().environment_light();
    bool on = sky.intensity > 0.f;
    row_label("Use own light", label_w);
    // Turned on, it starts at what the map bakes with now, so ticking the box alone changes nothing.
    if (kit::Checkbox(kit::label("##env_on"), &on)) {
        s.session().set_environment_light(on ? s.session().law_environment_light() : model::SkySettings{});
        return;
    }
    if (!on) {
        ImGui::SameLine();
        const model::SkySettings standard = s.session().law_environment_light();
        char text[96];
        std::snprintf(text, sizeof text, "Same as the editor's: %.3f", standard.intensity);
        dim_text(text);
        return;
    }
    // The colour under the mouse while it is being dragged: written once, when the drag ends.
    static std::optional<std::array<float, 3>> dragged;
    std::array<float, 3> colour = dragged.value_or(std::array{sky.colour_linear.x, sky.colour_linear.y, sky.colour_linear.z});
    row_label("Colour", label_w);
    if (kit::ColorEdit3(kit::label("##env_colour"), colour.data(), ImGuiColorEditFlags_Float | ImGuiColorEditFlags_NoInputs)) dragged = colour;
    if (ImGui::IsItemDeactivatedAfterEdit() && dragged) {
        sky.colour_linear = {colour[0], colour[1], colour[2]};
        s.session().set_environment_light(sky);
    }
    if (!ImGui::IsAnyItemActive()) dragged.reset();
    row_label("Brightness", label_w);
    ImGui::SetNextItemWidth(-FLT_MIN);
    NumberEdit edit;
    if (number_field(kit::label("##env_intensity"), sky.intensity, {.min = 0.001, .max = 100, .decimals = 3}, edit)) {
        sky.intensity = static_cast<f32>(edit.on(sky.intensity));
        s.session().set_environment_light(sky);
    }
    item_tooltip("ux3.sky_brightness");
}

void draw_fog(Shell& s, float label_w) {
    g_fog_y = ImGui::GetCursorPosY();
    kit::SubHeading("Fog");
    draw_fog_body(s, label_w);
    // Level & Rules lists the light sections through this call; the post-process lives in the same resource as the fog.
    draw_post_process(s, label_w);
}

void draw_fog_body(Shell& s, float label_w) {
    if (!level_look_applies_in_game(s)) dim_text(ui_text("ux3.look_not_applied"));
    row_label("Density", label_w);
    ImGui::SetNextItemWidth(-FLT_MIN);
    fog_density_field(s);
    const std::vector<LightId>& lights = fog_lights(s);
    row_label("Fog lights", label_w);
    if (lights.empty()) {
        dim_text("None yet: tick Light in the air on a point or spot light.");
        return;
    }
    kit::Text(kit::format("%zu", lights.size()));
    ImGui::SameLine();
    if (kit::Button("Select##fog_lights", kit::Kind::Secondary, kit::Size::Sm)) s.controller.select_box({}, lights, ui::SelectMode::Replace);
    if (ImGui::IsItemHovered()) kit::SetTooltip("Select every light with Light in the air.");
}

void draw_post_process_body(Shell& s, float label_w) {
    const ui::PostLook& post = ui::post_look(s.controller);
    switch (post.state) {
    case ui::PostState::NoLevel:
        dim_text("Open a level to change its post-process.");
        return;
    case ui::PostState::Unreadable:
        dim_text(("This level's post-process cannot be read, so it cannot be edited here: " + post.error).c_str());
        return;
    case ui::PostState::GameDefaults:
        dim_text("Uses the game's defaults (no fog, the Low contrast tone curve, exposure 0).");
        if (kit::Button("Customize##post", kit::Kind::Secondary, kit::Size::Sm)) report(s, ui::customize_post(s.controller));
        if (ImGui::IsItemHovered()) kit::SetTooltip("Give this level its own post-process, starting from the game's defaults.");
        return;
    case ui::PostState::Own:
        break;
    }
    dim_text("Exposure, tone curve and bloom: how bright the picture is and how highlights roll off and glow.");
    if (!level_look_applies_in_game(s)) {
        dim_text("This level's game mode draws the game's default post-process, so these values show only in a match game mode.");
    }
    kit::SubHeading("Exposure");
    post_group(s, post.look, ui::PostGroup::Exposure, label_w);
    kit::SubHeading("Tone curve");
    post_group(s, post.look, ui::PostGroup::ToneCurve, label_w);
    kit::SubHeading("Bloom");
    post_group(s, post.look, ui::PostGroup::Bloom, label_w);
    dim_text("The preview draws bloom only while its Bloom option is on.");
    if (kit::TreeNodeEx(kit::label("Advanced (raw values)##post"), ImGuiTreeNodeFlags_None)) {
        dim_text("Values whose effect is not known. They are shown as stored.");
        post_group(s, post.look, ui::PostGroup::Advanced, label_w);
        ImGui::TreePop();
    }
    dim_text("On Quest: the export's Platforms report says whether these values are kept, reduced or dropped (under fog parameters).");
}

void draw_post_process(Shell& s, float label_w) {
    kit::SubHeading("Post-process");
    draw_post_process_body(s, label_w);
}

}  // namespace echo::shell

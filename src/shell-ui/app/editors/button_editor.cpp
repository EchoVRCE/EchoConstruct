#include "interact_editors.hpp"
#include "editor_kit.hpp"
#include <ui/inspect_setup.hpp>
#include <imgui.h>
#include <cstdio>
#include <span>
#include <variant>
#include "../kit_imgui.hpp"

// U1b: the Button card (CR15ButtonInteractCR), for stock buttons and the ones Gameplay > Add Button copies.
namespace echo::ui::inspect::interact {
using namespace editor_kit;
namespace {

const FieldSpec kButtonFields[] = {
    {.field = "requiredpressdistance", .label = "Press distance",
     .tooltip = "How far the hand must push the button in before it counts as pressed.", .widget = Widget::Float,
     .min = 0.f, .max = 0.5f, .speed = 0.001f, .unit = "m", .group = "Press"},
    {.field = "maxpressdistance", .label = "Travel", .tooltip = "How far the button can be pushed in.",
     .widget = Widget::Float, .min = 0.f, .max = 0.5f, .speed = 0.001f, .unit = "m", .group = "Press"},
    {.field = "releasedownmargin", .label = "Release margin",
     .tooltip = "How far the button must come back out before a press is released.", .widget = Widget::Float,
     .min = 0.f, .max = 0.5f, .speed = 0.001f, .unit = "m", .group = "Press", .advanced = true},
    {.field = "releasesidemargin", .label = "Side release margin",
     .tooltip = "How far the hand may slide off sideways before the press is released.", .widget = Widget::Float,
     .min = 0.f, .max = 0.5f, .speed = 0.001f, .unit = "m", .group = "Press", .advanced = true},
    {.field = "attachmodelname", .label = "Model", .tooltip = "Model the button is attached to.",
     .widget = Widget::Symbol, .group = "Model"},
    {.field = "attachrefpointname", .label = "Refpoint", .tooltip = "Refpoint on that model the button sits at.",
     .widget = Widget::Symbol, .group = "Model"},
    event_spec("pressstartedevent", "Press started", "Event sent when a hand starts pushing the button."),
    {.field = "pressedevent", .widget = Widget::Hidden},   // drawn by press_event_row
    event_spec("releasedevent", "Released", "Event sent when the button is let go."),
    event_spec("fullydepressedevent", "Fully pushed in", "Event sent when the button reaches the end of its travel."),
    // Drawn by the card's custom rows (degrees, split vectors); listed so Advanced greys them.
    {.field = "requiredpressangle", .widget = Widget::Hidden},
    {.field = "triggerminbounds.x", .widget = Widget::Hidden, .channel_fields = {"triggerminbounds.y", "triggerminbounds.z"}},
    {.field = "triggermaxbounds.x", .widget = Widget::Hidden, .channel_fields = {"triggermaxbounds.y", "triggermaxbounds.z"}},
    {.field = "buttonbox.position.x", .widget = Widget::Hidden,
     .channel_fields = {"buttonbox.position.y", "buttonbox.position.z"}},
    {.field = "buttonbox.halfsize.x", .widget = Widget::Hidden,
     .channel_fields = {"buttonbox.halfsize.y", "buttonbox.halfsize.z"}},
    {.field = "component_flags", .label = "Touch only", .tooltip = "Only a hand touching the button presses it.",
     .widget = Widget::Bool, .group = "Behaviour", .flag_bit = 0x10},
    {.field = "component_flags", .label = "Stay down when pressed",
     .tooltip = "The button locks down after it is pressed instead of springing back.", .widget = Widget::Bool,
     .group = "Behaviour", .flag_bit = 0x20},
};

const FieldSpec kPressAngle{.field = "requiredpressangle", .label = "Press angle",
                            .tooltip = "How far off straight-on the push may come and still press the button.",
                            .widget = Widget::Float, .min = 0.f, .max = 180.f, .speed = 0.5f, .unit = "deg"};

const SplitVec3 kButtonVectors[] = {
    {{"triggerminbounds.x", "triggerminbounds.y", "triggerminbounds.z"},
     {.field = "triggerminbounds", .label = "Trigger min corner",
      .tooltip = "Lowest corner of the volume the hand must enter to press, relative to the button.",
      .widget = Widget::Vec3, .min = -6.f, .max = 6.f, .speed = 0.005f, .unit = "m"}},
    {{"triggermaxbounds.x", "triggermaxbounds.y", "triggermaxbounds.z"},
     {.field = "triggermaxbounds", .label = "Trigger max corner",
      .tooltip = "Highest corner of the volume the hand must enter to press, relative to the button.",
      .widget = Widget::Vec3, .min = -6.f, .max = 6.f, .speed = 0.005f, .unit = "m"}},
    {{"buttonbox.position.x", "buttonbox.position.y", "buttonbox.position.z"},
     {.field = "buttonbox.position", .label = "Button box centre", .tooltip = "Centre of the moving part of the button.",
      .widget = Widget::Position, .min = -6.f, .max = 6.f, .speed = 0.005f, .unit = "m"}},
    {{"buttonbox.halfsize.x", "buttonbox.halfsize.y", "buttonbox.halfsize.z"},
     {.field = "buttonbox.halfsize", .label = "Button box size", .tooltip = "Full size of the moving part of the button.",
      .widget = Widget::Scale, .min = 0.f, .max = 6.f, .speed = 0.005f, .unit = "m"}},
};

const FieldSpec kPressEvent = event_spec("pressedevent", "Press event",
    "Event sent when the push passes the press distance. An On Event graph listening for it runs on every press.");

// Stock buttons copied by Add Button carry no press event, so the card leads with picking or making one.
void press_event_row(EditContext& ctx) {
    static char        new_name[64] = "";
    static std::string refusal;
    kit::SubHeading("Press event");
    const model::FieldValue* stored = ctx.value(kPressEvent.field);
    const Symbol64* event = stored ? std::get_if<Symbol64>(&stored->v) : nullptr;
    const bool unset = event == nullptr || static_cast<u64>(*event) == kNoEvent || static_cast<u64>(*event) == 0;
    if (unset) banner(kit::Tone::Warn, "No press event yet: nothing reacts to this button.");
    ctx.field(kPressEvent);
    if (kit::Button("New event")) {
        std::snprintf(new_name, sizeof new_name, "%s", free_event_name("button_pressed").c_str());
        refusal.clear();
        ImGui::OpenPopup("##new_press_event");
    }
    if (ImGui::IsItemHovered()) ::echo::shell::kit::SetTooltip("Make a new event for this button's press and select it.");
    if (ImGui::BeginPopup("##new_press_event")) {
        if (::echo::shell::kit::InputText(::echo::shell::kit::label("Name"), new_name, sizeof new_name)) refusal.clear();
        ::echo::shell::kit::BeginDisabled(new_name[0] == '\0', "why.name.empty");
        if (kit::Button("Create", kit::Kind::Primary)) {
            std::string why;
            if (const u64 minted = mint_event(ctx, new_name, refusal); minted != 0
                && !write_event(ctx, kPressEvent.field, minted, "Set press event", &why)) {
                refusal = "The event was made, but the press event was not set: " + why;
            }
            if (refusal.empty()) ImGui::CloseCurrentPopup();
        }
        ::echo::shell::kit::EndDisabled();
        if (!refusal.empty()) banner(kit::Tone::Error, ui::shown_text(refusal.c_str()));
        ImGui::EndPopup();
    }
    ::echo::shell::kit::TextDisabled(::echo::shell::kit::format(unset ? "Pick an existing event above, or make a new one."
                              : "Listen for it with an On Event graph or a script card's event."));
}

void draw_button(EditContext& ctx) {
    press_event_row(ctx);
    degrees_row(ctx, kPressAngle);
    kit::SubHeading("Volume");
    for (const SplitVec3& row : kButtonVectors) vector_row(ctx, row);
}

void summary_ButtonFields(const EditContext& c, char* buf, std::size_t cap) { summarize_fields(c, kButtonFields, 2, buf, cap); }

const ComponentEditor kButtonEditor{
    .type_name = "CR15ButtonInteractCR", .title = "Button", .fields = kButtonFields, .draw = draw_button, .order = 40, .summary = summary_ButtonFields};
const ComponentEditorRegistration kButtonRegistration{kButtonEditor};

}  // namespace

std::span<const SplitVec3> button_vectors() { return kButtonVectors; }

}  // namespace echo::ui::inspect::interact

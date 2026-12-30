#pragma once
// B5: the button, touch, grab and constraint cards (the trigger volume is box_volume_editor.cpp). The writers are exposed so tests drive the same
// code the cards run.
#include <ui/event_xref.hpp>
#include <ui/inspect.hpp>
#include <array>
#include <string_view>

namespace echo::ui::inspect::interact {

// Every card's event field: picked from the map's events, New... mints one.
constexpr FieldSpec event_spec(std::string_view field, std::string_view label, std::string_view tooltip) {
    return FieldSpec{.field = field, .label = label, .tooltip = tooltip, .widget = Widget::Event,
                     .source = event_symbols, .allow_new = true, .mint = mint_event, .group = "Events"};
}

// A vector the codec stores as three float leaves ("name.x", "name.y", "name.z").
struct SplitVec3 {
    std::array<std::string_view, 3> leaves;
    FieldSpec                       spec;   // widget, label, unit and range of the combined row
};

// Stages every leaf and commits one undo entry. False when a leaf is not a field of the component.
bool write_split_vec3(EditContext&, const SplitVec3&, Vec3 value);
// The engine stores the angle in radians; the card shows degrees.
bool write_degrees(EditContext&, std::string_view field, f32 degrees, std::string_view label);
// Writes an event symbol into an event field and commits one undo entry.
// False with `why` set (when given) if the field is not an event or the edit is refused.
bool write_event(EditContext&, std::string_view field, u64 event, std::string_view label, std::string* why = nullptr);

std::span<const SplitVec3> button_vectors();
// Card rows shared by the button card (button_editor.cpp) and the cards here.
void vector_row(EditContext&, const SplitVec3&);
void degrees_row(EditContext&, const FieldSpec&);

}  // namespace echo::ui::inspect::interact

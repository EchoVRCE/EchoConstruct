#pragma once
// The inspector's finished widgets for panels that edit values outside a component card (the material panel's
// Colors section, custom editor bodies). Everything here draws with ImGui and lives in echo_editors, except the
// colour conversions, which are plain math.
#include <ui/inspect.hpp>
#include <span>
#include <string_view>

namespace echo::ui::inspect {

enum class WidgetEdit : u8 { None, Changed, Committed };

// The new layout: numbers, switches and texts in component cards are the shared fields (shell_layout.hpp).
void set_shared_fields(bool on);
bool shared_fields();

// Call once per frame for each card header, with the point a click should land on (screen pixels):
// section_header_spot(id) then reports it.
void remember_section_header(std::string_view id, float x, float y);

// The label column of one row: plain label, hover tooltip (`tooltip`, then `note`, then a "Field: <name>" footer
// when `field_name` is set). The widget that follows lands in the value column.
void row_label(std::string_view label, std::string_view tooltip, std::string_view field_name = {},
               std::string_view note = {});

// One labelled row for any stored value, picking the widget from the spec (Auto picks by the value's type). `mixed`
// shows a dash for values that differ across a multi-selection. Changed while dragging, Committed on release.
WidgetEdit draw_value(const FieldSpec&, model::FieldValue&, bool disabled = false, bool mixed = false);

// A colour row over 3 or 4 floats stored in `space`. hdr: the picker edits the colour scaled into [0, 1] and a
// separate intensity drag carries the scale, so stored components above 1 survive unclamped. A negative alpha
// (an engine "unset" marker) is kept as is.
WidgetEdit colour_edit(std::string_view label, std::span<f32> channels, ColourSpace space, bool hdr,
                       std::string_view tooltip = {}, bool disabled = false);

// A stored value as its row shows it (degrees for `radians`, the distance for `squared`), and back.
model::FieldValue shown_value(const FieldSpec&, model::FieldValue stored);
model::FieldValue stored_value(const FieldSpec&, model::FieldValue shown);

f32 srgb_from_linear(f32) noexcept;
f32 linear_from_srgb(f32) noexcept;
// Picker colour (sRGB, max component <= 1) and intensity of a stored colour; join reverses split exactly enough
// that a value round-trips to within float rounding.
struct HdrColour { Vec3 srgb; f32 intensity; };
HdrColour split_hdr(Vec3 stored, ColourSpace) noexcept;
Vec3      join_hdr(const HdrColour&, ColourSpace) noexcept;

}  // namespace echo::ui::inspect

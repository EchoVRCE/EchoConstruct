#pragma once
// W2-F5: viewport handles for the box and sphere shapes an object owns on its scene node, drawn in its card's colour.
// Volume cards call it from their own handles callback, so each kind keeps one colour for its fields and its shapes.
#include <ui/inspect.hpp>

namespace echo::ui::inspect {

void owned_shape_handles(HandleContext&, u32 colour_rgba, std::string_view label);

}  // namespace echo::ui::inspect

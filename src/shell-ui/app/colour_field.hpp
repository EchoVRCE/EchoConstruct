#pragma once
// The colour row of Details, beside the fields of ui/shell_layout.hpp and with their rules: one pick is one undo step.

#include <optional>
#include <span>

#include <echo_contracts.hpp>
#include <ui/names.hpp>
#include <ui/shell_layout.hpp>

namespace echo::shell {

struct NamedColour {
    const char* name{};
    Rgb         srgb{};
};
std::span<const NamedColour> object_colours();
std::span<const NamedColour> light_colours();

// `shown` is sRGB; empty draws "Mixed". Preview and Final leave the picked colour in `now`. Keep passing the colour from
// before the pick as `shown` during a Preview.
FieldState colour_field(const ui::UserLabel&, const std::optional<Rgb>& shown, std::span<const NamedColour> names, Rgb& now);

}  // namespace echo::shell

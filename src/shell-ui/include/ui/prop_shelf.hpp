#pragma once
// The game's props as the Library lists them: a name for each that no other has, and what it is for.
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::ui {

// In the order the Library shows them.
enum class PropGroup : u8 { Walls, Floors, Diamonds, Tubes, Barriers, Grips, Lights, Doors, Windows, More, SmallParts, Count };
const char* prop_group_label(PropGroup) noexcept;

// `name` is the plain name; an engine name says more, and is empty when the game's is not known.
PropGroup prop_group(std::string_view name, std::string_view engine_name);

// The plain name of each engine name. Alike ones say what tells them apart, "Wall A (Dyson)" and "Wall A (Combustion)",
// and get a number when their names don't.
std::vector<std::string> distinct_prop_names(std::span<const std::string> engine_names);

}  // namespace echo::ui

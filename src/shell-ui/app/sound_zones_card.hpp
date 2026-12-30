#pragma once
// B7: the Inspector's Sound zones card. Zones live in the stored scene file (persist::author_sound_zones), not in
// objects, so the card lists them while nothing is selected.
#include <functional>
#include <optional>

#include <imgui.h>

#include "shell.hpp"

namespace echo::shell {

void draw_sound_zones_card(Shell&);
void draw_echo_areas(Shell&);   // the new layout's list, in Map settings > Sound
// The Reverb zone template (persist::kReverbZoneHalfExtents, the default reverb) standing on `floor`, one undo
// entry; on success the object selection is cleared so the card shows the new zone.
Status place_reverb_zone(Shell&, const Vec3& floor);
// Every zone's hull bounds, the card's zone brighter, while the card is on screen.
void draw_sound_zone_outlines(ImDrawList*, const std::function<std::optional<ImVec2>(const Vec3&)>& to_screen);

}  // namespace echo::shell

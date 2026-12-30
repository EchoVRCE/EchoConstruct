#pragma once
// The values a script keeps on each object that runs it: times, points, distances, events, links. Changed in one place,
// Details > Script; the Script page shows the same rows read only.

#include <span>
#include <string>

#include <echo_contracts.hpp>

namespace echo::shell {

struct Shell;

// `objects` all run the script `asset`, the last picked one first. An edit reaches every one of them as one undo step.
bool script_has_values(Shell&, std::span<const ActorId> objects, u64 asset);
void draw_script_values(Shell&, std::span<const ActorId> objects, u64 asset, bool locked);
// The right-click menu of the item just drawn: copies the script's values, or pastes copied ones into it.
void script_values_menu(Shell&, std::span<const ActorId> objects, u64 asset, const std::string& script, bool locked);
void draw_script_values_read_only(Shell&, std::span<const ActorId> objects, u64 asset);

}  // namespace echo::shell

#pragma once
#include <functional>
#include <span>
#include <string>

#include <ui/map_mistakes.hpp>

namespace echo::ui { class EditorController; }

namespace echo::shell {

// What the objects in the map name of one of `objects`, before it is deleted.
std::vector<ui::LostLink> links_to_objects(const ui::EditorController&, std::span<const ActorId> objects);

// A worker looks for lost links and wrong places after a map opens; until it is done the problem check misses them.
bool map_mistakes_known(const ui::EditorController&);
void finish_map_mistakes(const ui::EditorController&);   // here and now, unless they are known

// "Door 2 used Button 3, which was deleted, so that part of its script does nothing now." All `links` lead to one object.
std::string lost_link_text(std::span<const ui::LostLink> links, const std::string& gone_name, const std::function<std::string(ActorId)>& name_of);

}  // namespace echo::shell

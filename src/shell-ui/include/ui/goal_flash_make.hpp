#pragma once
// GOALFLASH-V3 P-FLASH: the Goal flash starter's graphs (core, room-light shards, objects shards) stored and attached to
// the level host as one undo step, for the Graph panel and graph.from_starter alike.
#include <echo/scripting/event_registry.hpp>
#include <echo/scripting/graph_starters.hpp>
#include <ui/controller.hpp>

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::ui {

// The ticked objects' rows (flash_rows): one per (object, material, flash parameter); a flash_first colour (the goal
// lasers) is marked for the core graph.
std::vector<script::FlashTarget> goal_flash_targets(const EditorController&, std::span<const script::Literal> objects);

struct GoalFlashMade {
    std::vector<std::string> graphs;   // the core first, then "<name>_lights_1of3", ..., "<name>_objects_1of2"
    std::string              status;
    std::vector<std::string> warnings;   // "SCR.STARTER.PATH_UNSUPPORTED: 3 ticked objects are left out ..."
};
// instantiate_flash for `starter` with the level's runtime-light count, then every graph stored under `name` (or
// name_2, ... when one of its names is taken) and attached to the level host, all one undo step; a refusal anywhere adds no graph or attachment
// (inside an agent batch, the batch is that one step), though relay names already minted stay registered. Relay events the args leave unset are minted as "<name>_blue_goal" / "<name>_orange_goal".
Result<GoalFlashMade> make_goal_flash(EditorController&, script::EventRegistry&, const script::StarterLibrary&, const script::NodeCatalog&,
                                      const script::Starter&, std::string_view name, std::vector<script::StarterArg> args, std::string label);

}  // namespace echo::ui

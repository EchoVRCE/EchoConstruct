// The game has two kinds of model part, and a step sees only one of them. "Show or hide an object" looks for a CModelCS;
// everything imported and most of a level's own props are instance models, which stock scripts switch with
// EnableComponentNode. Asked for the wrong kind, the game writes an error to its log and does nothing.
#pragma once

#include <optional>
#include <string_view>
#include <vector>

#include <echo/scripting/graph_commands.hpp>

namespace echo::script {

struct ModelParts {
    std::vector<u64> models;      // the names of its CModelCR parts
    std::vector<u64> instances;   // of its CInstanceModelCR parts
    bool             fixed{};     // it is drawn as fixed scenery
};
ModelParts model_parts(const model::Actor&);

enum class NeededPart : u8 { None, Model, Instance };
// What the game looks for when it runs a step of this type.
NeededPart needed_part(std::string_view step);
// The input of the step that holds the part's name.
std::string_view part_port(NeededPart);

inline constexpr std::string_view kShowModelType = "ShowModelNode";

// The graph with every "Show or hide an object" on an object made of instance models turned into the step the game's own
// scripts use there, naming the object's part. nullopt: nothing to turn. `asset`: the script's name in the game, by which
// a step without an object finds the ones the script runs on.
std::optional<AuthoredGraph> with_instance_switches(const AuthoredGraph&, const model::Document&, std::string_view asset);

}  // namespace echo::script

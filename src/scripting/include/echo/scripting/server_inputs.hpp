#pragma once
// Inputs a game server's program knows and the game's own step does not. The catalogue lists them on their node and
// the graph keeps them, <level>.server.json carries them, and the script compiled for PC or Quest is built without them.
#include <echo/scripting/graph_commands.hpp>

#include <optional>
#include <string>
#include <string_view>

namespace echo::script {

struct ServerInput {
    std::string_view node, port;
    PinType          type{};
    bool             tried{};   // seen working in the real game
};
inline constexpr ServerInput kServerInputs[] = {
    {"R15DamageableRespawnNode", "hold", PinType::Bool, false},
    {"R15NetChangeTeamNode", "userid", PinType::Int, false},
};

const ServerInput* server_input(std::string_view node_type, std::string_view port);
std::string        server_input_note(const ServerInput&);

// `g` as the PC and Quest compiler takes it: without these inputs and the value nodes only they used. nullopt when
// `g` sets none of them.
std::optional<AuthoredGraph> without_server_inputs(const AuthoredGraph& g, const NodeCatalog&);

}  // namespace echo::script

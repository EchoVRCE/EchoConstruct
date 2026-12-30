// A static object is part of the level, and so is its wall: a script can hide the object, but it can't move it, and the wall
// stays. The game works out where fixed scenery is drawn when the level loads and not again when a script sets its place.
#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/document-model/document.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <ui/controller.hpp>

namespace echo::ui {

struct FixedWall {
    ActorId object{};
    u32     node{};         // the step that opens or moves it
    bool    can_move{};     // let_scripts_move works on it, as on every imported model
    bool    moves{};        // the script moves it, not only shows, hides or switches it
};

// What this step opens or moves in vain. `host`: the object the script runs on.
std::optional<FixedWall> fixed_wall_of(const model::Document&, const script::AuthoredGraph&, const script::GraphNode&, std::optional<ActorId> host);
// The same for all steps of a script that something leads to, each object once, with the static objects that hang on one it moves.
std::vector<FixedWall> fixed_walls(const model::Document&, const script::AuthoredGraph&, std::span<const ActorId> hosts);

// One undo step. Nothing is changed if one of them can't be.
Status let_scripts_move(EditorController&, std::span<const ActorId>);

// `who`: a name, or "this object". The title of VAL.SCRIPT.TARGET says the same.
std::string fixed_wall_text(std::string_view who);
inline constexpr std::string_view kFixedWallLight = "Baked lighting doesn't cover what scripts can move, so its light can look a little different afterwards.";
// For the server file, which doesn't know whether the object has a wall.
inline constexpr std::string_view kFixedWallOnServer =
    "Your script opens or moves this object, but it is fixed scenery: it won't move in the game, and if it has a wall, the wall stays solid, on a server too. "
    "Let scripts move it, then export again.";

// A step such as "Set an object's light brightness" works on a light part (CLightCR) of an object. The game's files hold no such
// part, and a light placed in the editor belongs to the level even when it is attached to an object. So the step does nothing.
bool changes_object_light(const script::GraphNode&);
// Those of a script that something leads to.
std::vector<u32> object_light_steps(const script::AuthoredGraph&);
// Only what is known: two of the game's own scripts use that step; nobody has seen it in a map made here.
inline constexpr std::string_view kLightlessHint =
    "Lights you place belong to the map, not to an object. The game's own scripts use the step \"Change a light's colour\" for those. "
    "Nobody has seen it work in a map made here yet, so try it in the game first.";

// A step that works on a model part its object doesn't have (echo/scripting/model_parts.hpp). In the game it does nothing.
struct MissingPart {
    enum class Why : u8 { Fixed, OtherKind, NoSuchName };   // Fixed: once scripts may move the object, the step works
    ActorId object{};
    u32     node{};
    Why     why{};
};
std::vector<MissingPart> missing_parts(const model::Document&, const script::AuthoredGraph&, std::span<const ActorId> hosts);

// The export names the object's part in this step by itself, so there is nothing to fill in.
bool export_finds_part(const model::Document&, const script::AuthoredGraph&, const script::GraphNode&, std::optional<ActorId> host);

}  // namespace echo::ui

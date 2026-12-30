#pragma once
// The instance colour a placement shows at rest, shared by the preview's scene and the baker so both
// light a team-coloured emitter alike.
#include <echo_contracts.hpp>
#include <echo/bakes/colour_sources.hpp>
#include <echo/document-model/document.hpp>

#include <array>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace echo::bakes {

// The colorspace port of every SetInstanceModelColor node in the stock scripts, as each script's own code
// sets it (script_colorspace.inc, from the lifted graphs).
struct ScriptColorspaceRow {
    u64 script;
    u64 node;
    u32 colorspace;
};
std::span<const ScriptColorspaceRow> script_colorspace_rows() noexcept;

// How one node, or a whole script when its nodes agree, holds the colour it sets: port value 0 is Linear,
// 1 is Gamma. nullopt for a node the table does not hold, or a script whose nodes differ.
std::optional<ScriptColourSpace> script_node_colour_space(u64 script_asset, u64 node) noexcept;
std::optional<ScriptColourSpace> script_colour_space(u64 script_asset) noexcept;

// The instance colour the engine keeps for a script colour: w = -max(w, 0) at colorspace
// 0, which the shaders read as linear rgb; colorspace 1 keeps w, and the VS raises rgb to 2.2.
std::array<f32, 4> script_instance_colour(ScriptColourSpace, std::array<f32, 4> stored) noexcept;

// The goal script's (codecs::kGoalScriptAsset) rest colour on its CScriptCR row, as the instance colour the
// engine keeps: team_index == team1 ? orange_color_linear : blue_color_linear, each a script variable the
// row may override.
std::array<f32, 4> goal_rest_colour(const model::ComponentInstance& script, bool* team_overridden = nullptr);

// The colours a launch tube's scripts (cea83dc6 + 39978d1a) put on its mouth and ring placements at
// rest, by the owning actor's nodeid. Each replaces the rows' stored colour.
std::unordered_map<u64, std::array<f32, 4>> tube_rest_colours(const model::Document& doc);

// A colour variable's name hash and id, as the scripts match it; a variable this file does not know comes back
// as {variable, 0}.
struct ScriptVarNames {
    u64 name;
    u64 id;
};
ScriptVarNames script_var_names(u64 variable) noexcept;

// Whether an override row (its id and name columns) names `variable`, a colour variable's name hash or id,
// matched as script_set_variable and the rest colours above match it.
bool script_var_row_matches(const model::FieldValue* row_id, const model::FieldValue* row_name, u64 variable);

// The REAL4 that decides an actor's colour at rest when a script decides it: the goal's own team colour, or
// the colour of the launch tube whose mouth or ring the actor is. `stored` is the value as the variable holds
// it (an override row, else the script's default), in the variable's own space.
enum class ScriptColourKind : u8 { Goal, LaunchTube };
struct ScriptColourSite {
    ScriptVarRef       var;
    std::array<f32, 4> stored{};
    ScriptColourKind   kind{};
};
std::optional<ScriptColourSite> script_colour_site(const model::Document&, const model::Actor&);

// Every actor whose rest colour `var` decides: the goal itself, or the tube's mouths and rings.
std::vector<ActorId> script_colour_members(const model::Document&, const ScriptVarRef& var);

// The rows whose r, g, b, a the preview and the baker read as the actor's instance colour: its static-instance
// row and its instance-model rows, bar the lowspec one (the highspec row is the one drawn).
std::vector<const model::ComponentInstance*> colour_rows(const model::Actor&);

// law_vertex_colour's instance term: rgb^2.2, or rgb itself when a < 0 (colorspace 0).
std::array<f32, 3> instance_colour_term(const std::array<f32, 4>& colour) noexcept;

}  // namespace echo::bakes

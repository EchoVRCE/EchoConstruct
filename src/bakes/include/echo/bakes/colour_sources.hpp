#pragma once
// Every source that can change the colour a prop shows, which one drives it, and the script-colour writer
// (MATERIALS_SPLITTER §6.0, §8, audit R2-5). FROZEN by packet P0; packet C1 implements it.
//
// R2-5: there is deliberately no team-index writer. A goal's or tube's team index may be its gameplay side, so
// the Colour section edits only the REAL4 colour variable the current team index selects.
//
// A script colour is shown and edited as two parts: the colour as the game displays it at full value (sRGB)
// and a brightness, the largest linear channel. Stock team colours sit at brightness 0.905, not 1.

#include <echo/codecs/material_params.hpp>
#include <echo/document-model/document.hpp>
#include <echo_contracts.hpp>

#include <array>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace echo::bakes {

enum class ColourSourceKind : u8 { MaterialTint, MaterialGlow, Texture, VertexColour, ScriptTeam, InstanceColour, Look };
enum class ColourTerm : u8 { Albedo, Emission, Screen };

// How a script colour variable is stored, by the colorspace port of the SetInstanceModelColor node that
// applies it (rest_colour's script_colour_space): 0 is linear rgb, 1 is sRGB raised to 2.2 by the VS.
enum class ScriptColourSpace : u8 { Linear, Gamma };

// One script colour variable on one actor's CScriptCR, matched by name or id as rest_colour matches it.
struct ScriptVarRef {
    ActorId           actor{};
    Symbol64          component{};   // the script component's instance name
    u64               variable{};    // the variable's name hash or id
    ScriptColourSpace space{ScriptColourSpace::Linear};
    bool operator==(const ScriptVarRef&) const = default;
};

struct ColourSource {
    ColourSourceKind                    kind{};
    ColourTerm                          term{};
    bool                                drives{};    // the source that decides what is shown (§6.0 law)
    std::string                         label;       // "Team colour (script)", "Material: arena_panel_blue", ...
    std::string                         note;        // "The material is shared by 24 props; ..."
    std::array<f32, 4>                  value{};     // LINEAR rgba as the source holds it
    std::optional<ScriptVarRef>         script_var;  // ScriptTeam
    std::optional<codecs::MaterialRef>  material;    // MaterialTint, MaterialGlow, Texture
    std::optional<u32>                  colour0;     // VertexColour: the COLOR0 rgba8 this picker edits
};

using ShadersetBytes = std::function<bool(u64 shaderset, std::vector<u8>& out)>;

// `count_users` false leaves the counts in the notes at 0: they walk the whole map, too slow for each of many objects.
// `known` keeps what each model's shaders do with the colour, for a caller that asks about many objects of one map.
using ColourUseOfModel = std::unordered_map<u64, codecs::ColourUse>;
std::vector<ColourSource> colour_sources(const model::Document&, ActorId, const ShadersetBytes&, bool count_users = true,
                                         ColourUseOfModel* known = nullptr);

// Writes `value` (already in the variable's own space) to the override row, appending one when none exists.
Status set_script_colour_override(model::ComponentInstance& script, ScriptVarRef, std::array<f32, 4> value);

// Whether two stored colours are one colour: equal to within the round-off of a display round trip.
bool same_script_colour(const std::array<f32, 4>& a, const std::array<f32, 4>& b);

}  // namespace echo::bakes

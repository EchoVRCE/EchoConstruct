#pragma once
// GOALFLASH-V3 §4.6: a light port is shown and authored by the light's name; its literal keeps the engine id stock
// stores. The panel picker, the panel label and the agent's read and write all go through here.
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <echo/document-model/document.hpp>
#include <echo/scripting/graph_commands.hpp>

namespace echo::ui {

inline constexpr std::string_view kDeletedLight   = "deleted light";
inline constexpr std::string_view kNoLightChosen  = "no light chosen";   // a light port with no literal yet
inline constexpr std::string_view kThisLevelLabel = "this level";
inline constexpr std::string_view kAnotherLevelLabel = "another level";   // a level port holding anything but ~0

// What a light literal names: the light's name and agent handle, or "deleted light" and no handle when no light of
// the document has the engine id.
struct LightRef {
    std::string                name;
    std::optional<std::string> handle;   // "l:<document id>"
};
LightRef    light_ref(const model::Document&, u64 engine_id);
std::string light_label(const model::Document&, u64 engine_id);
std::string light_handle(const model::SceneLight&);
std::string light_choice_label(const model::SceneLight&);   // "<name> (<kind>)"

// The label a literal shows on a port with a role (the light's, or "this level"); nullopt for a port without one.
std::optional<std::string> role_literal_label(const model::Document&, std::string_view node_class, std::string_view port,
                                              const script::Literal&);

struct LightChoice {
    std::string label;
    u64         engine_id{};
};
// The picker for a level_light port. A port a target set fills per light is read-only and shows the set's rule; a port
// with no literal shows "no light chosen". Lights sharing a name add "<k> of <n>, at <x>, <y>, <z>" (their place among
// the lights of that name, and their position in whole metres) to their entries and to the current label.
struct LightLiteralModel {
    std::string                current;
    bool                       read_only{};
    std::vector<LightChoice>   choices;    // the document's lights whose label contains the filter (any case), in order
    std::optional<std::size_t> selected;   // the current light's entry in `choices`
};
LightLiteralModel light_literal_model(const model::Document&, const script::AuthoredGraph&, u32 node, std::string_view port,
                                      std::string_view filter = {});

// The agent's write: "l:<id>" or an exact light name. An unknown light is refused SCR.LIGHT.UNKNOWN; a name several
// lights share is refused SCR.LIGHT.AMBIGUOUS, listing each as "l:<id> (<kind>)".
Result<script::Literal> light_literal_from_text(const model::Document&, std::string_view text);

}  // namespace echo::ui

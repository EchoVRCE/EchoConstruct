#pragma once
// BAKE_LIGHTS_AUTHORING §6.1, frozen by LS0; packet LM builds journal_lights.cpp. Light edits as journaled
// commands. Every one is refused before journaling when the lights it leaves break model::check_lights (§4.1),
// so undo can only reach legal states. Each writes through DocumentEditor's light methods, field by field.
#include <array>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <echo/document-model/scene_lights.hpp>
#include <echo/persistence/project.hpp>

namespace echo::persist {

// Schema 3.4 snapshots carry Document::lights; a 3.3 project takes its lights once from the stored scene body
// (codecs::import_scene_lights). LM bumps kCurrentSchema to this.
inline constexpr SchemaVersion kFirstSchemaWithLights{3, 4};

// What one light holds besides its id, its owner and its place in the row order.
struct LightState {
    std::string name;
    Trs         pose;        // world when unattached, else local to the owner
    bool        baked{true};
    std::array<u8, model::kSceneLightRowBytes> row{};
};
struct NewLight {
    LightState                 state;
    std::optional<ActorId>     attached_to;
    std::optional<std::size_t> position;   // index in Document::lights; nullopt appends
};

// After it applies, the light is Document::lights[position] (or the last one), with a fresh LightId.
Result<AuthoredCommand> author_add_light(const model::Document&, const NewLight&, std::string label);
// Name, pose, baked and row as one edit. Equal non-zero `coalesce` keys merge, so a drag is one undo entry.
Result<AuthoredCommand> author_set_light(const model::Document&, LightId, const LightState& next, std::string label,
                                         CommandId coalesce = {});
// LIGHT.ID_CLASH's fix, the one edit that changes an engine id: the light takes `name` and the id minted from it.
// Refused when the id is 0 or any light already holds it.
Result<AuthoredCommand> author_remint_light(const model::Document&, LightId, std::string name, u64 engine_id,
                                            std::string label);
// Legal on every level (D4). Undo restores each light at its index with its id.
Result<AuthoredCommand> author_delete_lights(const model::Document&, std::span<const LightId>, std::string label);
// Attach to `owner` (nullopt detaches), keeping the world pose.
Result<AuthoredCommand> author_attach_light(const model::Document&, LightId, std::optional<ActorId> owner,
                                            std::string label);
// The step an actor delete's compound carries: every light attached to a deleted actor detaches, world pose kept.
Result<AuthoredCommand> author_detach_lights_of(const model::Document&, std::span<const ActorId> deleted,
                                                std::string label);
// Parts (light edits and any others) as ONE undo entry, refused when the lights after every part break
// check_lights.
Result<AuthoredCommand> author_light_compound(const model::Document&, std::vector<AuthoredCommand> parts,
                                              std::string label);
// At open (§6.5): check_lights' findings as Errors naming each light. The project opens; export refuses.
std::vector<Diagnostic> check_lights_at_open(const model::Document&);
// At open (LIGHT.SUN_COUNT): the first sun in row order stays the sun and every later one becomes a plain directional
// light, outside the history. Returns the names of the lights it changed; a second call changes none.
std::vector<std::string> keep_one_sun(model::Document&);

}  // namespace echo::persist

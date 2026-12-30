#pragma once
// QO1: the project's optional Quest overrides (Document::quest_overrides). One gesture is one journal entry holding
// the whole layer before and after, as undo, redo and the snapshot carry it. Only a Quest export reads the layer.
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/project.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace echo::persist {

// Sorts both lists; a later actor override of the same kind or texture row of the same name replaces the earlier
// one; an actor's Hide drops its other overrides; a texture row asking for nothing is dropped.
void normalize_quest_overrides(model::QuestOverrides&);

// The layer becomes `next`, normalized; undo restores the layer `doc` holds now.
AuthoredCommand author_set_quest_overrides(const model::Document& doc, model::QuestOverrides next, std::string label);

// `layer` with `actor`'s overrides replaced by `wanted` (their `actor` is set here); empty clears the actor.
model::QuestOverrides with_actor_overrides(model::QuestOverrides layer, ActorNameHash actor,
                                           std::vector<model::QuestActorOverride> wanted);

// "auto", or comma separated "hide", "lod-1", "lod-2", "asset:<hex>". The assistant's and Inspector's text form.
std::string quest_actor_text(const model::QuestOverrides&, ActorNameHash actor);
std::optional<std::vector<model::QuestActorOverride>> parse_quest_actor_text(std::string_view text, ActorNameHash actor);

// "" or ';' separated "<texture>=<footprint>[@<max size>]" / "<texture>=@<max size>", footprint "raw" or an ASTC block.
std::string quest_textures_text(const model::QuestOverrides&);
std::optional<std::vector<model::QuestTextureSetting>> parse_quest_textures_text(std::string_view text);

// "", "raw", or a 2D ASTC block such as "6x6".
bool valid_quest_footprint(std::string_view) noexcept;

}  // namespace echo::persist

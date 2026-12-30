// Which CModelCR rows the game shows at rest.
#pragma once

#include <optional>
#include <unordered_set>

#include <echo/document-model/document.hpp>
#include <echo/foundation/primitives.hpp>

namespace echo::codecs {

// Where a stock script's nodes can show a model (ShowModel, EnableModel, EnableModelSceneSet;
// script_model_show.inc, from the lifted graphs): nowhere, on its own actor only (every such node's actor port
// is self), or also on an actor it names. Each node acts on the one actor in its actor port; none has a port
// that extends to that actor's children. nullopt for a script that was not lifted.
enum class ScriptModelReach : u8 { None, OwnActor, NamedActors };
std::optional<ScriptModelReach> script_model_reach(u64 script_asset) noexcept;
// Whether one of the script's show nodes reads its actor port from this actor variable (an actordata row's id
// or name; script_model_show_actors.inc).
bool show_node_reads_actor_variable(u64 script_asset, u64 variable) noexcept;

// A canvas override or a shared canvas re-textures the actor's model: a screen.
bool canvas_receiver(const model::Actor&) noexcept;

enum class ModelRest : u8 {
    StartVisible,    // component_flags has StartVisible (SModelCD::SProperties bit 0x10)
    ShownByScript,   // the actor runs a script that can show a model on its own actor
    Button,          // a button's model: CR15ButtonInteractCS init shows it without either
    Hidden,          // nothing shows it at rest: a script that names it, or one above a button (#209b), shows it later
};

// The one answer to "is this model row visible at rest in the game?", read by the preview's scene, the bake's
// gather and the census. Build one per document state; it scans the document once.
class RestModels {
public:
    explicit RestModels(const model::Document&);

    // `model_row` is a CModelCR row of `actor`.
    ModelRest at_rest(const model::Actor& actor, const model::ComponentInstance& model_row) const;
    bool      visible(const model::Actor& actor, const model::ComponentInstance& model_row) const {
        return at_rest(actor, model_row) != ModelRest::Hidden;
    }
    // What the editor's viewport draws: the rows visible at rest, and a screen's model so the screen can be
    // seen and edited.
    bool drawn_in_editor(const model::Actor& actor, const model::ComponentInstance& model_row) const {
        return visible(actor, model_row) || canvas_receiver(actor);
    }
    // For listings of what an object draws, never for the viewport or the bake: whether the game can ever draw
    // the row. The rows above, and a row hidden at rest on an actor another script's show node names in its
    // actor port, which that script shows later.
    bool ever_drawable(const model::Actor& actor, const model::ComponentInstance& model_row) const {
        return drawn_in_editor(actor, model_row) || shown_later_.contains(static_cast<u64>(actor.id));
    }

private:
    std::optional<model::FieldRef> flags_;
    std::unordered_set<u64>        script_shown_;   // ActorId
    std::unordered_set<u64>        shown_later_;    // ActorId: named in a show node's actor port
    std::unordered_set<u64>        owned_buttons_;  // ActorId: a button with no script of its own under a scripted ancestor
    std::unordered_set<u64>        free_buttons_;   // ActorId
};

}  // namespace echo::codecs

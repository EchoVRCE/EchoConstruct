#pragma once
// Props from the user's own models (W3-F4): a model this project imported, placed as a new object with a prop
// kind's components and the model's collision built from a chosen shape, as ONE undo step. ImGui-free: the New
// Object picker, the Assets drag, validation and the MCP tools all call this.
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/codecs/collision_hull.hpp>
#include <ui/controller.hpp>

namespace echo::ui {

struct PropModel {
    std::string      name;     // the import's name ("crate", "crate_2")
    std::vector<u64> meshes;   // its parts' Mesh resource names, in part order
};

// Every model this project imported whose parts are all still Document meshes, in import order.
std::vector<PropModel>   prop_models(const EditorController&);
std::optional<PropModel> find_prop_model(const EditorController&, std::string_view name);

struct PropPlacement {
    PropModel               model;
    Vec3                    at{};
    codecs::CollisionShape  shape{codecs::CollisionShape::Simplified};
    std::vector<CsNameHash> components;   // the prop kind's required components; only the ones the prop lacks are added
    std::string             label{"Add prop"};
};

// Places one more copy of the model (EditorController::place_import_instance: static, its collision preset and
// materials as the import's), adds `components` to the part that draws the model and builds every part's
// collision as `shape`, all in one undo entry, and selects it. `placed` gets the actor the components went on.
// A refusal anywhere leaves the level and the undo history as they were.
Status place_prop(EditorController&, const PropPlacement&, ActorId* placed = nullptr);

// Any static prop made a prop drawing `model` (one part): its static model swapped to the import, after which the game
// and the export treat it as one more placement of that import (its collision generated from the mesh, built as
// `shape`), and `components` it lacks added. ONE undo step. Refused for a multi-part import, an object with no
// static model, and an import no static prop in this level draws yet (it has no asset row to load from).
Status make_prop_with_model(EditorController&, ActorId, const PropModel& model, codecs::CollisionShape shape,
                            std::span<const CsNameHash> components, std::string label);

// The actor among a placement's `ids` that a prop's components belong on: the first that draws a model.
std::optional<ActorId> prop_actor(const model::Document&, std::span<const ActorId> ids);

}  // namespace echo::ui

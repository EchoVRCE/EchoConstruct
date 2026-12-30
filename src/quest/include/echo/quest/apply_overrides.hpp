#pragma once
// QO1 (QUEST_PLAN §3.5, §4.9): the project's optional Quest overrides, applied to a copy of the document only when
// the export target is Quest. Every applied override writes one Override entry; an override naming an actor the
// project no longer has writes QS.OVERRIDE.MISSING_ACTOR and is skipped. An empty layer changes nothing and writes
// nothing. The user's document is never touched.
#include <cstdint>
#include <span>
#include <unordered_map>

#include <echo/platform/platform.hpp>
#include <echo/quest/budget.hpp>
#include <echo/quest/report.hpp>
#include <echo/quest/texture_quest_encode.hpp>

namespace echo::quest {

struct QuestExportPlan {
    model::Document       doc;                           // the document the export writes
    BudgetOptions         budget;                        // the cap, and Fit unless the project keeps full size textures
    QuestTextureOverrides textures;                      // per-texture footprint and size, for the Q4b encoder
    std::unordered_map<u64, u64>         replaced_assets;   // actor nodeid -> the model drawn instead
    std::unordered_map<u64, std::int8_t> lod_bias;          // actor nodeid -> its LOD bias (-1, -2)
    std::vector<u64>      keep_separate;                 // actor nodeids the merge leaves alone, sorted
    model::QuestWorld     world = model::QuestWorld::Project;
    bool                  keep_all_lights{};             // QuestOverrides::keep_all_lights: F9 keeps every runtime light
};

// Win10: the document unchanged, nothing reported. Android: Hide removes the actor, its descendants and the lights
// attached to them from the copy (with their kept-bake pins and visibility rules); ReplaceAsset and LodBias go to
// the plan's maps for the emitter and the budget; the texture cap, Fit, texture rows and the world go to the plan.
// A report entry the report refuses is a defect and refuses the plan.
Result<QuestExportPlan> plan_platform_export(const model::Document&, platform::Platform target, ConversionReport&);

// Takes the actors under `roots` out of the document, with the lights attached to them, their kept-bake pins and visibility rules.
void remove_actors(model::Document&, std::span<const ActorId> roots);

// Numbers every component table's rows 0 to n-1 again, in their order: a table with a gap can't be written.
void close_row_slots(model::Document&);

// Which model an actor draws, as the emitter resolves it.
struct ActorModel {
    ActorNameHash actor{};
    AssetKey      model{};
};

// Sets BudgetMesh::lod_bias from the plan's per-actor LOD bias; a mesh several actors draw takes the strongest.
void apply_lod_bias(std::span<BudgetMesh>, const QuestExportPlan&, std::span<const ActorModel>);

// The layer with a QS.BUDGET.SUGGEST suggestion taken: textures no longer kept at full size, and LOD bias on the actors drawing
// the suggested meshes (ratio 0.5 is -1, 0.25 is -2). A hidden actor stays hidden; other overrides are kept. The
// caller commits it with persist::author_set_quest_overrides, one undo step.
model::QuestOverrides with_budget_suggestion(model::QuestOverrides, const BudgetPlan&, std::span<const ActorModel>);

}  // namespace echo::quest

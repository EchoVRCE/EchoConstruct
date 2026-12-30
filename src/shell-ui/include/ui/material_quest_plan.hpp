#pragma once
// MATED P5 (frozen by seam S0): what a material becomes on Quest, which controls Quest converts or loses, and the
// Issues it raises. Quest never drops an edited control silently: every edited socket is Kept, Converted (with an
// Info mark) or a loss (with a Warning mark on the control and MAT.QUEST.LOSS in Issues). The decision is
// quest::decide_material with draws_of built from the Document's props and import meshes (a project material has
// no corpus draws). Conversions are applied with the frozen primitives of texture_recipe.hpp. Design: section 4.5.
#include <ui/material_api.hpp>
#include <ui/material_uv.hpp>
#include <ui/preflight.hpp>
#include <echo/importers/texture_recipe.hpp>

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace echo::ui {
enum class QuestOutcome : u8 { Same, StandIn, BasicStandIn, NotAvailable, Unknown };
enum class QuestLossKind : u8 { Ignored, MapLost, Converted, Clipped };
struct QuestLoss {
    EditedSocket socket_id;
    std::string  label;
    QuestLossKind kind{};
    std::string sentence;   // shown on the control and in the Issues row
};
enum class QuestConversionKind : u8 {
    FoldBaseIntoColourMap,      // colour map x tint x intensity (channel ops)
    FoldGlowIntoGlowMap,        // glow map x colour x strength, clipped at 1 (channel ops)
    FoldBumpIntoNormalMap,      // scale_normals
    FoldSurfaceIntoSurfaceMap,  // R + metal offset, G x sqrt roughness (channel ops)
    FoldOpacityIntoMap,         // opacity map alpha x opacity (channel ops on A)
    RemapCutoff,                // remap_cutoff(from = the material's threshold, to = the stand-in's)
    TilingIntoMeshUv,           // the Quest copy of each imported part gets `uv`
};
struct QuestConversion {
    QuestConversionKind kind{};
    u64 input{};                                 // the map it changes (0 for TilingIntoMeshUv)
    std::array<importers::ChannelOp, 4> ops{};   // the channel-op kinds
    f32 normal_scale{1.f};                       // FoldBumpIntoNormalMap
    f32 cutoff_from{.5f}, cutoff_to{.5f};        // RemapCutoff
    UvTransform uv{};                            // TilingIntoMeshUv
};
struct QuestMaterialPlan {
    QuestOutcome outcome{QuestOutcome::Unknown};
    u64 stand_in{};
    std::string stand_in_label;
    std::vector<QuestLoss> losses;               // one per edited socket Quest converts, clips or drops
    std::vector<QuestConversion> conversions;
    std::string summary, why;                    // the badge line; why: Unknown's reason
};
QuestMaterialPlan quest_material_plan(const EditorController&, ResourceId material);   // cached by fingerprint
// Bumped each time a background read of the game files finishes, so a plan left Unknown while it read is asked again.
u32 quest_world_generation() noexcept;
inline bool g_mutant_quest_badge_stale = false;   // must-fail: the editor never asks again after the read finishes
const QuestLoss*  quest_loss_of(const QuestMaterialPlan&, const EditedSocket& socket_id);
const QuestLoss*  quest_loss_of(const QuestMaterialPlan&, std::string_view name);   // a curated socket: "colour", ...
// Pure; the Quest export (FA-Q-01) applies it to the PC map's pixels before encode_for_quest. E_ARGS for
// TilingIntoMeshUv (a mesh conversion, not a pixel one).
Result<importers::RecipeImage> apply_quest_conversion(const QuestConversion&, const importers::RecipeImage& map);
void material_quest_findings(const EditorController&, std::vector<PreflightFinding>&);   // Export intent
inline bool g_mutant_quest_silent_losses  = false;   // must-fail: losses computed, no finding raised
inline bool g_mutant_quest_opacity_kept   = false;   // must-fail: an edited opacity on a stand-in counts as kept
inline bool g_mutant_quest_corpus_draws   = false;   // must-fail: draws_of reads the corpus, so a project material has none
}  // namespace echo::ui

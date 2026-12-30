#pragma once
// What the Quest export did to one level's cost, kept on the report as data for the windows that draw it: the objects it
// combined, the ones it left separate and why, and the level's load beside the stock Quest levels'.
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <echo/quest/budget.hpp>
#include <echo/quest/emit_quest.hpp>
#include <echo/quest/static_merge.hpp>

namespace echo::quest {

struct QuestMapObject {
    u64         actor{};
    std::string name;
};
struct QuestMergedMesh {
    std::string                 name;      // "Merged mesh 3"
    std::vector<QuestMapObject> objects;   // the ones drawn as this mesh
    u32                         vertices{}, triangles{};
};
struct QuestSeparateObject {
    QuestMapObject object;
    KeptReason     reason{};
    std::string    script;   // Scripted: the script that uses it, when known
};

struct QuestSimplerModel {
    std::string name;   // of one of its copies
    u32         copies{}, triangles{}, triangles_now{}, simpler{};   // as in SimplerModel
};

struct QuestLevelSummary {
    std::string                      level;
    std::string                      not_merged;   // why nothing was combined; empty when the merge ran
    std::vector<QuestMergedMesh>     merged;
    std::vector<QuestSeparateObject> separate;
    // Static objects in the busiest spot of the map, as the merge counts them.
    u32 spot_draws_before{}, spot_draws_after{};
    u64 spot_triangles_before{}, spot_triangles_after{};
    u32 lost_detail{};   // combined objects drawn at a lower detail than on PC
    u32 lost_detail_nearby{};   // of those, the ones a player gets closer to than PC shows them so
    std::vector<QuestSimplerModel> simpler;   // the user's own models that look simpler up close, heaviest first
    u64 spot_triangles_limit{};
    u64 mesh_bytes_before{}, mesh_bytes{}, mesh_bytes_limit{};   // vertices and indices of the static objects' models
    bool joined_see_through{};   // glass was combined
    u32 relit{};         // combined objects whose light is visibly, if slightly, different from PC's

    // The whole level as exported, each model counted once, as the stock levels below are.
    u64                      draws{}, triangles{}, objects{};
    u64                      texture_bytes_before{}, texture_bytes{};   // probes included
    std::vector<TextureStep> textures;                                  // the ones the export reduced
    std::vector<CostItem>    heaviest_textures, heaviest_models;        // bytes and triangles, heaviest first
    std::vector<LevelLoad>   stock;                                     // every stock Quest level, by name
    std::string              heaviest_stock_draws, heaviest_stock_triangles, heaviest_stock_textures;   // level names
    u64                      stock_draws{}, stock_triangles{}, stock_texture_bytes{};                   // their maxima

    std::size_t combined_objects() const;
};

// `name_of_actor` gives an object's shown name.
QuestLevelSummary summarize_level(std::string level, const MergeReport&, const LevelCost&, const QuestBudget&,
                                  const std::function<std::string(u64)>& name_of_actor);

// "Wall panel, Lamp, Lamp 2 and 9 more".
std::string first_names(std::span<const QuestMapObject>);
// A sentence for one object: "It moves or has physics.".
std::string_view kept_reason_text(KeptReason) noexcept;
// The same, naming the script: "The script 'Doors' uses it.".
std::string kept_reason_text(const QuestSeparateObject&);

// The merge's report lines, then the summary itself. `level` is the PC level row. Numbers the report again.
Status report_merge(QuestLevelSummary, const AssetKey& level, ConversionReport&);

// emit_quest saw the merged package; the ledger must account for the one the PC file holds. `original_carry` is
// plan_carry over the load list before the merge.
void ledger_against_original(std::vector<LedgerRow>&, const Package& original, const Package& merged, const CarryPlan& original_carry);
// The same, computing the carry as emit_quest does.
Status ledger_against_original(std::vector<LedgerRow>&, const Package& original, const Package& merged, std::span<const AssetKey> original_list,
                               std::span<const ParentArchive> chain, std::span<const ProjectBank>, const QuestExportContext&);

// One build of the map: its package, the rows written beside it and what it loads.
struct LedgerMap {
    const Package&                 package;
    std::span<const MapRow>        beside;
    std::span<const AssetKey>      load_list;
    std::span<const ParentArchive> chain;
};
inline constexpr std::string_view kQuestCopyRule = "QS.F15.QUEST_COPY";
std::string content_mark(std::span<const u8>);   // size and sha256
// The Quest copy of a map lacks its hidden objects and PC-only scripts; the ledger must account for the PC map. Names the rows
// the copy holds with other bytes and the rows it no longer has, in the report too. A kQuestCopyRule entry's `replacement` is
// the content_mark of the copy's row before its conversion, for verify_reimport.
Status ledger_against_pc_map(std::vector<LedgerRow>&, const LedgerMap& pc, const LedgerMap& copy, std::span<const ProjectBank>, ConversionReport&,
                             const QuestExportContext&);

}  // namespace echo::quest

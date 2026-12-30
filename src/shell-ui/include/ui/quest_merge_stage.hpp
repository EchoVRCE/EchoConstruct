#pragma once
// The Quest export's merge of static objects (QUEST-PLAN 3.3): works out what may be combined from the document, the
// scripts and the Quest settings, and runs quest::merge_static on the finished PC package. The PC package is never changed.
#include <atomic>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <echo/quest/apply_overrides.hpp>
#include <echo/quest/merge_report.hpp>
#include <ui/map_builder.hpp>

namespace echo::ui {

struct QuestMergeStageInput {
    const BuiltMap&                  map;
    const ExportSnapshot&            from;   // what `map` was built from
    std::string_view                 level;
    const std::filesystem::path&     pc_corpus;
    const quest::QuestExportContext& ctx;
    const quest::QuestExportPlan&    plan;
    std::span<const quest::AssetKey> load_list;
    const std::atomic<bool>&         cancel;
};
struct QuestMergeStage {
    quest::MergeOutput                   output;
    std::unordered_map<u64, std::string> script_of;   // by object: the script that keeps it separate

    void name_scripts(quest::QuestLevelSummary&) const;
};
// The objects the user added or moved, by nodeid.
std::vector<u64> added_or_moved(const model::Document&);
// Refuses only when cancelled (quest::kEmitCancelled). report.discarded set: use the unmerged package.
Result<QuestMergeStage> merge_quest_level(const QuestMergeStageInput&);

}  // namespace echo::ui

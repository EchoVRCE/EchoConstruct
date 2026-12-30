#include <ui/headset_export.hpp>

#include <algorithm>

#include <echo/quest/quest_map_writer.hpp>
#include <ui/controller.hpp>
#include <ui/level_layers.hpp>
#include <ui/map_builder.hpp>

namespace echo::ui {

std::filesystem::path headset_pack(const ExportOutcome& outcome, const std::filesystem::path& folder) {
    if (outcome.stage != JobStage::Finished || outcome.quest.status != TargetStatus::Written || outcome.quest.pack.empty()) return {};
    const auto [folder_end, pack_at] = std::ranges::mismatch(folder, outcome.quest.pack);
    return folder_end == folder.end() ? outcome.quest.pack : std::filesystem::path();
}

std::vector<std::string> levels_beside_map(const persist::ProjectSettings& project, const model::Document& doc, std::string_view map) {
    std::vector<std::string> names;
    if (project.host_copy_suffix) {
        const Result<HostCopyPlan> plan = host_copy_plan(project, map);
        if (!plan.has_value()) return names;
        names.push_back(plan.value().host_copy);
        for (const auto& [stock, copy] : plan.value().siblings) names.push_back(copy);
        return names;
    }
    for (const auto& [stock, copy] : shipped_level_renames(doc, project.level_name, map))
        if (copy != map) names.push_back(copy);
    return names;
}

std::vector<std::string> stock_levels_beside_map(const persist::ProjectSettings& project, const model::Document& doc) {
    constexpr std::string_view kAnyName = "map";
    std::vector<std::string>   names;
    if (project.host_copy_suffix) {
        const Result<HostCopyPlan> plan = host_copy_plan(project, kAnyName);
        if (!plan.has_value()) return names;
        names.push_back(plan.value().host);
        for (const auto& [stock, copy] : plan.value().siblings) names.push_back(stock);
        return names;
    }
    for (const auto& [stock, copy] : shipped_level_renames(doc, project.level_name, kAnyName))
        if (copy != kAnyName) names.push_back(stock);
    return names;
}

std::optional<std::string> usual_headset_level(std::string_view mode, std::string_view made_from) {
    if (made_from == "mpl_lobby_b_combat") return std::nullopt;   // played as a lobby, but it is not the main one
    if (mode == "arena") return "mpl_arena_a_lowspec";
    if (mode == "social") return "mpl_lobby_b2_lowspec";
    return std::nullopt;
}

void choose_headset_level(JobRequest& request, const EditorController& controller, std::string_view map) {
    const persist::ProjectSettings& project = controller.session().settings();
    // The Quest headset window sets headset_test_pack with the level the user picked there, "Its own level" included.
    const bool chosen = request.quest_replace_level || (project.quest_export && project.quest_export->headset_test_pack);
    if (!request.targets.quest || chosen) return;
    const std::optional<std::string> usual = usual_headset_level(controller.play_preset().key, project.level_name);
    if (!usual || (*usual != project.level_name + std::string(quest::kQuestLevelSuffix) && !levels_beside_map(project, controller.document(), map).empty())) return;
    request.quest_replace_level = usual;
    request.quest_replace_acknowledged = request.quest_level_by_mode = true;
}

bool plays_in_stock_rooms(const JobRequest& request, const ExportOptions& options, const std::string& level) {
    if (request.host_copy || options.level_renames.empty()) return false;
    // No Quest level fits a combat map, and it doesn't start there yet: its file keeps the game's room names instead of being refused.
    if (level.starts_with("mpl_combat_")) return true;
    return request.quest_headset_test_pack && request.quest_replace_level == level + std::string(quest::kQuestLevelSuffix);
}

std::optional<Diagnostic> replace_script_refusal(std::string_view map, std::string_view replaced, std::span<const ScriptModule> scripts) {
    if (quest::quest_load_name(map, quest::QuestApk::Standard) == replaced) return std::nullopt;   // it keeps its name there
    const u64 name = static_cast<u64>(rad_hash(map));
    for (const ScriptModule& script : scripts) {
        const bool unreadable = script.dll.empty();
        if (!unreadable && !script_names_level(script.dll, name)) continue;
        return Diagnostic{Severity::Blocking, "QUEST.PACK.REPLACE_SCRIPT",
                          (unreadable ? "The script '" + script.name + "' could not be read, so the editor cannot tell whether it loads this map by its own name"
                                      : "The script '" + script.name + "' loads this map by its own name")
                              + ". That name does not work while the map takes a stock level's place. Choose \"Its own level\" instead.",
                          script.name, std::nullopt};
    }
    return std::nullopt;
}

}  // namespace echo::ui

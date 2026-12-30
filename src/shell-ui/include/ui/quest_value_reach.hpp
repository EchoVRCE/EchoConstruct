#pragma once
// Whether a changed script value reaches Quest, for the interface to say before an export. Cheap enough for every
// frame: the game files are read on another thread.
#include <echo/document-model/document.hpp>

#include <filesystem>
#include <string>
#include <string_view>

namespace echo::ui {

enum class QuestReach : u8 {
    Checking,   // not known yet, or no Quest game data is chosen: say nothing
    Reaches,
    Rebuilt,    // the Quest export rebuilds the script for it, and its report says when that fails
    PcOnly,
};
struct QuestValueReach {
    QuestReach  reach{};
    std::string why;   // PcOnly and Rebuilt: plain words for a tooltip
};

// Settings > Quest game data folder. Changing it drops what is known.
void set_quest_value_data(const std::filesystem::path& quest_data);

// A constant inside a stock script, spelled as in model::ScriptConstEdit ("node_<hex>", "targetpos.x"). Changing it.
QuestValueReach quest_value_reach(const std::filesystem::path& corpus, u64 asset, std::string_view node, std::string_view port);

// The values an object keeps for its script. They travel with the map, so this asks only whether Quest has the script.
QuestValueReach quest_object_value_reach(const std::filesystem::path& corpus, u64 asset);

}  // namespace echo::ui

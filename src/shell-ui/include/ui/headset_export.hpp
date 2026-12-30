#pragma once
// What decides whether an exported map may go on a headset ("Install on headset", app/quest_headset_ui.cpp).
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <ui/play_job.hpp>

namespace echo::ui {

// How an Export ended.
struct ExportOutcome {
    JobStage     stage{JobStage::Failed};
    TargetResult quest;
};
// The pack that export wrote inside `folder`; empty when it did not finish or wrote none there, whatever lies on disk.
std::filesystem::path headset_pack(const ExportOutcome&, const std::filesystem::path& folder);

// The levels an export of `map` writes beside it, such as Dyson's celebration rooms; empty: the map is one level.
std::vector<std::string> levels_beside_map(const persist::ProjectSettings&, const model::Document&, std::string_view map);
// The stock levels those are copies of.
std::vector<std::string> stock_levels_beside_map(const persist::ProjectSettings&, const model::Document&);

// The Quest level that matches of a game mode load: the one a map of that mode takes the place of when nobody chose.
std::optional<std::string> usual_headset_level(std::string_view mode, std::string_view made_from);
// Fills in quest_replace_level for the open map when the project names none, so an ordinary export writes the pack the Quest
// headset window installs. A map of several levels keeps its own name unless it is a copy of that very level.
void choose_headset_level(JobRequest&, const EditorController&, std::string_view map);

// True when the Quest file loads the game's own rooms by their stock names, not copies of them: the map takes the place of the
// very level it was copied from. A pack of several levels can't take a stock level's place.
bool plays_in_stock_rooms(const JobRequest&, const ExportOptions&, const std::string& level);

// A script the map runs on the headset, as its PC module; empty: the module could not be read.
struct ScriptModule {
    std::string         name;
    std::span<const u8> dll;
};
// Why `map` cannot take the place of the Quest level `replaced`: a script loads the map by its own name, which the headset
// does not know then, or cannot be read. Checked on the PC modules, as the Android ones split the name over instructions.
std::optional<Diagnostic> replace_script_refusal(std::string_view map, std::string_view replaced, std::span<const ScriptModule>);

}  // namespace echo::ui

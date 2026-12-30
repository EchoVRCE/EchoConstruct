#pragma once

#include <filesystem>
#include <string>
#include <string_view>

#include <echo/foundation/primitives.hpp>

namespace echo::ui {

// Below the player's Echo VR folder: where EVR-Runtime looks for maps.
inline constexpr const char* kPlayerMapsFolder = "bin\\win10\\plugins\\echomaps\\maps";

// EVR-Runtime loads a player's own map in place of the social lobby, or of its two wings, only when a server allows it.
bool is_social_lobby(std::string_view level);   // with or without the Quest name's ending
inline constexpr const char* kLobbyOnlyForYou =
    "Players won't see it: EVR-Runtime always shows them the game's own social lobby. You can still try your map yourself with Play.";

// The line EVR-Runtime's team adds to its list of maps that every player gets:
//   "pc/dev/my_map.kfclvl": {"sha256": "<64 hex>", "notes": "My map by Me"}
// Reads the whole file for its sha256. A .zip is a Quest pack.
Result<std::string> map_list_line(const std::filesystem::path& file, std::string_view title, std::string_view author);

// Writes that line and what to do with it beside an exported file. `level`: the level the file loads as; the team's list
// takes no social lobby, so for one an earlier export's text goes.
inline constexpr const char* kForEveryoneFile = "FOR-EVERYONE.txt";
void write_for_everyone(const std::filesystem::path& file, std::string_view title, std::string_view author, std::string_view level);

// What the editor says after a successful Export: where the file is and what other players need.
struct ExportShareInfo {
    std::string location;   // the exported file, full path
    std::string needs;      // one line for the person who will receive the map
};

ExportShareInfo export_share_info(const std::filesystem::path& exported_file);

// The user guide shipped in docs\ beside the executable.
std::filesystem::path user_guide_path(const std::filesystem::path& app_dir);

}  // namespace echo::ui

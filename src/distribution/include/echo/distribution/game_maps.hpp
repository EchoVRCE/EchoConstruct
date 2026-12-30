#pragma once
// The editor's maps in the game's maps folder (maps_folder in play.hpp), beside the player's own. A file there is the
// editor's only when a list in that folder names it with this very content; any other file is backed up before its name
// is used. Each function refuses a maps folder that is a link, or lies behind one, and changes nothing there.
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/foundation/primitives.hpp>

namespace echo::dist {

struct MapBackup {
    std::filesystem::path file;     // where it was
    std::filesystem::path backup;   // <maps folder>\..\backup\<name> <date time>.kfclvl, which no loader reads
};

struct GameInstall {
    std::filesystem::path  map;       // the first file's copy
    std::vector<MapBackup> backups;   // of every file replaced that `project` didn't export
};

// Copies the files to <maps_dir>\<name>.kfclvl, all of them or none. `project` tells the user's maps apart; its own
// earlier export is replaced without a backup. Somebody else's file (an export by 0.2.1 or older too) is backed up once
// and kept; of the user's other maps the last kOwnBackups per name are kept. When a backup fails nothing is replaced
// and it refuses with kBackupFailed. When a file can't be replaced, those before it are put back; `not_put_back` gets
// the ones that couldn't be, and the refusal names their backups.
Result<GameInstall> install_into_game(std::span<const std::filesystem::path> files, const std::filesystem::path& maps_dir,
                                      std::string_view project = {}, std::vector<MapBackup>* not_put_back = nullptr);
inline constexpr const char* kBackupFailed = "PLAY.MAP_BACKUP";
inline constexpr std::size_t kOwnBackups = 3;

// Puts the backed up file back in place of the editor's copy; the backup stays. Refuses when the file there is neither
// the editor's nor gone.
Status put_map_back(const MapBackup&);

// The file says MapLoaderApi below kScriptNamesLoaderApi in its version info, or doesn't say. Such a loader runs no script
// programs, and it puts a map's name into the paths the game opens. FileVersion doesn't tell: own builds share numbers.
bool is_older_map_loader(const std::filesystem::path& dll);

// Why the game's loader can't load this map file under this name, with what to do; nullopt when it can.
std::optional<Diagnostic> map_load_problem(const std::filesystem::path& kfclvl, std::string_view name,
                                           const std::filesystem::path& maps_dir, bool older_loader);
// The same before there is a file.
std::optional<Diagnostic> map_load_problem(bool scripts, std::string_view name, const std::filesystem::path& maps_dir, bool older_loader);
// The longest map name that loads with an older loader in Echo VR's usual folder.
inline constexpr std::size_t kNameForEveryPlayer = 31;

// What the `index`-th file of a test is called in the game.
std::string play_test_name(std::size_t index);

// Play's map for a test start, called play_test_name inside and outside (play_test_files.hpp), so it wins over the player's map of the same level. Takes earlier ones out first. Returns the copies in the order of `files`. Refuses PLAY.PLAYER_MAP_WINS when the
// game would load a player's file for that level instead.
Result<std::vector<std::filesystem::path>> put_test_map_in(std::span<const std::filesystem::path> files,
                                                           const std::filesystem::path& maps_dir);

// Removes what put_test_map_in put there. One that changed since stays. Fails when one can't be removed yet; the next
// call tries again.
Status take_test_maps_out(const std::filesystem::path& maps_dir);

}  // namespace echo::dist

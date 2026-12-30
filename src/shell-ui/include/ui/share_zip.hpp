#pragma once
// W7-SHARE: "Package for players", and the release checklist's rows.
//
// The package is a plain .zip of what the export already made (the .kfclvl, the headset's content-<map>.zip), how to
// install it with the map's info, and the changelog from the version notes. It is not a share format: an .eckit
// (share_files.hpp) carries editor content for other map makers. A map may hold the game's pieces it uses; a whole
// package of the game may not go in.
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/persistence/versions.hpp>
#include <ui/publish_info.hpp>

namespace echo::publish {
class StockList;
}

namespace echo::ui {

inline constexpr std::string_view kPlayerReadme = "INSTALL.txt";
inline constexpr std::string_view kQuestReadme = "INSTALL ON QUEST.txt";
inline constexpr std::string_view kPlayerChangelog = "CHANGELOG.txt";

// What an export wrote of one map; pc or quest_pack is empty when that half was not made.
struct ExportedMap {
    std::filesystem::path    pc;
    std::vector<std::string> beside;       // the other levels of a map made of several, as .kfclvl beside `pc`
    std::filesystem::path    quest_pack;   // with its INSTALL.txt beside it
};

struct PlayerZipMember {
    std::string     name;
    std::vector<u8> bytes;
};
struct PlayerZip {
    std::filesystem::path    file;
    std::vector<std::string> members;
    u64                      bytes{};
};

std::string player_readme(const PublishInfo&, const ExportedMap&);
// Saved and export versions, newest first, each with its note. "" when the project has none.
std::string player_changelog(std::span<const persist::VersionInfo>);
// The map's files, how to install them and (when there is one) the changelog.
Result<std::vector<PlayerZipMember>> player_zip_members(const ExportedMap&, const PublishInfo&, std::span<const persist::VersionInfo>);
// SHARE.ZIP.NOT_A_MAP: a map file holds something the export never writes, or can't be opened. SHARE.ZIP.GAME_DATA: it
// holds one of the game's own packages; the export's are named after the map (PC) or numbered after the game's (Quest).
Status check_player_zip(std::span<const PlayerZipMember>);
// Checks, then writes `out` through a temporary file beside it. Refused before anything is written.
Result<PlayerZip> write_player_zip(std::span<const PlayerZipMember>, const std::filesystem::path& out);

// "<map>_for_players.zip" beside the exported PC file, or beside the headset file when there is no other.
std::filesystem::path player_zip_path(const ExportedMap&);
// The whole action, on any thread, with the project's map info and versions.
Result<PlayerZip> package_for_players(const std::filesystem::path& project, const ExportedMap&, const std::filesystem::path& out);

// A file of the game, or something holding a 4 KiB block of one. For the small file made to edit together.
bool holds_game_bytes(std::span<const u8>, const publish::StockList&);

// Whether an agent op may write a file at the user-named `out`: an `extension` file (any case), not a folder, and not an
// existing file unless `replace`. Codes: <code>.EXISTS, <code>.NOT_<EXTENSION>, <code>.WRITE. `what` starts the message.
Status agent_write_target(const std::filesystem::path& out, std::string_view extension, std::string_view code, std::string_view what,
                          bool replace);
// share.zip's gate: a .zip (SHARE.ZIP.*).
Status player_zip_target(const std::filesystem::path& out, bool replace);
// share.export's gate: a .eckit (SHARE.FILE.*).
Status share_file_target(const std::filesystem::path& out, bool replace);

inline bool g_mutant_zip_skips_map_check       = false;   // --mutant zip-skips-map-check
inline bool g_mutant_zip_overwrites            = false;   // --mutant zip-overwrites: player_zip_target lets anything through
inline bool g_mutant_share_export_overwrites   = false;   // --mutant share-export-overwrites: share_file_target lets anything through

// ── Release checklist ───────────────────────────────────────────────────────────────────────────────
struct ReleaseFacts {
    bool                  level_open{};
    std::size_t           problems{};              // findings that block Export
    bool                  has_thumbnail{};
    std::string           title;
    bool                  played{};                // a Play of this map reached the game
    bool                  changed_since_play{};
    bool                  has_version{};           // a saved or export version exists
    bool                  changed_since_version{}; // the newest version is not the work as it stands
    std::filesystem::path exported_file;           // empty: not exported in this session
};
// What this run of the editor saw happen to `project`; written by the panels that see it, on the UI thread.
struct ReleaseSession {
    std::filesystem::path project;
    std::filesystem::path exported_file;
    u64                   versioned_revision{~0ull};   // EditorController::edit_revision when a version was last written
};
ReleaseSession& release_session();

enum class ReleaseStep : u8 { Problems, Thumbnail, Name, Played, Version, Exported };
struct ReleaseRow {
    ReleaseStep step{};
    bool        done{};
    std::string text;     // what is true now
    std::string action;   // the button that settles it; "" when done or when there is nothing to press
};
std::vector<ReleaseRow> release_checklist(const ReleaseFacts&);
std::string_view        release_step_key(ReleaseStep);   // "problems", "thumbnail", "name", "played", "version", "exported"

}  // namespace echo::ui

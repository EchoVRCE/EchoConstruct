#pragma once
// A map as a file that holds only the user's own content: the list of changes against the game level or New map template
// it started from (map_base.hpp), and the user's own models, pictures, sounds and scripts. The other side builds the
// map from its own copy of the game.
//
// Never in it: game data (holds_game_bytes and persist::check_origin run before writing and on opening) or
// what is worked out from it (made_again.hpp), a folder or user name of this PC, author fields inside the user's own
// files (author_fields.hpp), undo history, versions, finished lighting. project_parts.hpp lists every part of a project.
//
// It may hold the user's own box shapes and the names of game files, never the files themselves. Export and Open
// lead here only in a build with ECHO_CHANGES_FILES (app/changes_map.hpp).
#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <ui/map_base.hpp>
#include <ui/project_assets.hpp>
#include <ui/publish_info.hpp>
#include <ui/rulers.hpp>
#include <ui/scene_groups.hpp>

namespace echo::ui {

inline constexpr std::string_view kChangesFileExtension = ".ecchanges";
inline constexpr u32              kChangesFileFormat = 1;

struct ChangesFileRequest {
    MapComparison                comparison;
    ImportSources                imports;
    TextureSources               pictures;
    CustomSoundSet               sounds;
    EditorLabels                 labels;
    model::mode::ModeSpec        mode;
    bakes::FinalQualitySetting   quality;
    PublishInfo                  info;
    std::vector<u8>              picture;   // the map's own, a PNG
    SceneProjectData             scene;
    RulerSet                     rulers;
    std::filesystem::path        hash_cache;   // LocalGame::hash_cache
    std::vector<Diagnostic>      notes;   // Info: what stays on this PC
};
// On the UI thread: only copies. Refuses what comparison_of refuses. The map's info, picture, folders, bookmarks and rulers
// are read beside the saved map.
Result<ChangesFileRequest> changes_file_request(const EditorController&, EditOps ops, std::filesystem::path templates);

struct ChangesFileWritten {
    std::shared_ptr<const MapBase> base;   // hand it to the next call, which then skips making it
    std::vector<std::string>       members;
    u64                            bytes{};
    std::vector<Diagnostic>        notes;
};
// On a worker. Nothing is written when a check refuses: CHANGES.GAME_DATA (game data, named), CHANGES.PRIVATE (a folder
// or user name of this PC). An own model or picture whose bytes name one is left out with a note: the map keeps its
// imported form.
Result<ChangesFileWritten> write_changes_file(ChangesFileRequest, const std::filesystem::path& out, std::shared_ptr<const MapBase> kept = nullptr);

// Shared by an opening and whoever may cancel it. The first of the two decides: a cancelled opening leaves no map behind,
// and one whose map is there can't be cancelled.
class OpeningCancel {
public:
    bool cancel() { return settle(State::Cancelled); }   // false: the map is there
    bool finish() { return settle(State::Finished); }    // false: it was cancelled
    bool cancelled() const { return state_ == State::Cancelled; }

private:
    enum class State { Running, Cancelled, Finished };
    bool settle(State to) {
        State was = State::Running;
        return state_.compare_exchange_strong(was, to) || was == to;
    }
    std::atomic<State> state_{State::Running};
};

// This PC's game and editor, which the map is built from.
struct LocalGame {
    std::filesystem::path            corpus;
    std::filesystem::path            templates;
    std::shared_ptr<const NameTable> names;
    EditOps                          ops;
    // game_hashes_file(). Empty: the game's files are all read again, up to a minute.
    std::filesystem::path            hash_cache;
    std::shared_ptr<OpeningCancel>   cancel;   // asked between the steps; the opening then ends as after a refusal
};
struct ChangesFileOpened {
    std::filesystem::path   project;   // for EditorController::open_project, which marks the scripts as somebody else's
    std::vector<Diagnostic> notes;
};
// On a worker. `file` counts as a stranger's: sizes and counts are limited, its names lead nowhere but into `folder`, and
// it can't set launch arguments (a note says when it wanted to) or game rules. `folder` must not exist; it holds the new project, or nothing after a
// refusal. CHANGES.OTHER_GAME: this PC's Echo VR is another version.
Result<ChangesFileOpened> open_changes_file(const std::filesystem::path& file, const std::filesystem::path& folder, const LocalGame&);

}  // namespace echo::ui

#pragma once
// Opens an exported .kfclvl as a new map: its files are unpacked into a folder of the editor's own and imported over the
// user's game files, as a Quest level's stage is. The .kfclvl is only read, and nothing in it runs.

#include <filesystem>
#include <memory>
#include <optional>
#include <string>

#include <echo/distribution/kfclvl_format.hpp>
#include <ui/map_files.hpp>
#include <ui/names.hpp>

namespace echo::dist { struct MapFile; }

namespace echo::ui {

class EditorController;
struct StagedQuestLevel;

bool is_exported_map(const std::filesystem::path& file);   // a .kfclvl by its ending, in any case

struct StagedMapFile {
    std::filesystem::path stage_root;     // <type>\<name>.bin as in the corpus, scripts\<asset>.dll
    std::string           name;           // the level name it was exported under
    std::string           gametype;       // the first it lists; empty when that is no gametype
    std::string           clone_source;   // the game's level it was made from; empty when none
    kfclvl::EngineLimits  engine_limits;
    std::size_t           left_out{};     // files no editor writes into a map; not unpacked
    std::shared_ptr<const MapMark> in_use;   // while it is held, no editor removes the folder
};

// Reads no session state. `stages`: where the unpacked maps go (map_file_stages), each open into a folder of its own.
// A damaged file leaves nothing behind.
Result<StagedMapFile> stage_map_file(const std::filesystem::path& file, const std::filesystem::path& corpus, const NameTable&,
                                     const std::filesystem::path& stages);
std::filesystem::path map_file_stages();   // <app data>\opened_maps

// Removes the unpacked maps that no running editor has open, at the start and before each open. Only folders with the
// editor's marker go. No project needs one: a save and an autosave copy the files into the project's own .level_data.
void remove_unused_map_stages();

// The map opens unsaved and under a name of its own, "<name>_copy". When it can't be opened, the open map stays.
Status open_map_file(EditorController&, const std::filesystem::path& file, const std::filesystem::path& corpus);

// What a map file can't give back, for the user.
std::string map_file_note();

// Whether a map's own files came from an exported .kfclvl, also after it was saved as a project. They are PC files, so
// unlike a Quest level's stage they keep no Quest originals.
bool is_map_file_stage(const std::filesystem::path& stage_root);

// What the level's own files don't hold but its next export needs again, from the stage of an opened map file.
void add_map_file_facts(const std::filesystem::path& stage_root, const NameTable&, dist::MapFile&);

}  // namespace echo::ui

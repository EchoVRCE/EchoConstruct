#pragma once
// A PC map holds a script that isn't the game's own as a program, never as a DLL (docs/formats/map_scripts.md).
#include <echo_contracts.hpp>
#include <echo/document-model/document.hpp>

#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace echo::ui {

// One of the game's 567 scripts, as the map loader counts them. is_game_script knows only those of the editor's census.
bool game_has_script(u64 asset);

// The program of the game's script `source` as this export changed it: other values, rewired steps, muted or copied
// buttons, other level names. `dll` is the changed copy. Refuses SCR.CHANGED.PROGRAM.
Result<std::vector<u8>> changed_script_program(const model::Document&, const std::filesystem::path& corpus, u64 source, std::span<const u8> dll);

// What an opened map file leaves in its stage beside scripts\<asset>.dll.
std::filesystem::path opened_program_path(const std::filesystem::path& files_root, u64 asset);   // scripts\<asset>.ecsp
std::filesystem::path opened_source_path(const std::filesystem::path& files_root, u64 asset);    // scripts\<asset>.source: the game script's hash
// The game's script an opened map's `asset` is under other level names; `asset` itself when nothing says so.
u64 opened_script_source(const std::filesystem::path& files_root, u64 asset);

// The scripts the document runs that a file holds as a DLL and that aren't the game's: maps of EchoConstruct up to 0.1.46.
// No map takes them any more, so Play and Export refuse with SCR.OLD.DLL, whose fix removes them.
std::vector<u64> old_script_dlls(const model::Document&, const std::filesystem::path& corpus, const std::filesystem::path& files_root);
Diagnostic       old_script_refusal(std::span<const u64> assets);

struct OpenedProgram {
    u64             source_asset{};   // what the level's rows name
    u64             asset{};          // what the map ships: another one when a level name in it changed
    std::vector<u8> program;
};
// The programs of an opened map file that the document's rows run, for a map exported as `map_name`: `level` and each
// renamed level are named by their new names, as level_scripts_for_export does it in a DLL.
Result<std::vector<OpenedProgram>> opened_programs(const model::Document&, const std::filesystem::path& files_root, std::string_view level,
                                                   std::string_view map_name, std::span<const std::pair<std::string, std::string>> level_renames);

}  // namespace echo::ui

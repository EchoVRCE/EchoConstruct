#pragma once
// "Save my map as a template" (FB-DP-08): the user's own maps kept as starting points under
// %APPDATA%\EchoConstruct\templates\<name>\<name>.emk2, and new maps copied from them.
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::ui {

class EditorController;

struct UserTemplate {
    std::string                     name;
    std::filesystem::path           folder;
    std::string                     level_name;
    std::filesystem::file_time_type saved;
};
// Newest first. Read on Home open and after a save, never per frame.
std::vector<UserTemplate> user_templates();
// Writes the open map, as it is on screen, to a new template; a taken name gets a suffix. The open project, its path
// and its dirty flag are unchanged. Info lines say what the template leaves out or includes.
Status save_as_template(EditorController&, std::string_view name);
// What save_as_template writes, without the controller: `write_project` writes the map (persist::save, so the
// document's derived_from marks go with it) to the path it is given; `project` is the open map's file ("" when it was
// never saved), whose "<stem>." sidecars are copied. Nothing else from the map's folder or the game files is copied.
struct TemplateWrite {
    std::string                                       wanted_name;
    std::string                                       map_name;
    std::filesystem::path                             project;
    bool                                              dirty{};
    std::function<Status(const std::filesystem::path&)> write_project;
};
Status write_user_template(const TemplateWrite&);
// Copies the template and its sidecars into <new_maps_dir()>/<new_map_name> (suffixed when taken), each file renamed,
// and returns the copy's project file. The caller opens it and gives the map `new_map_name`. A stock level's name is
// accepted: the map replaces that level when it is exported or played, and Export asks first.
Result<std::filesystem::path> new_from_template(const UserTemplate&, std::string_view new_map_name);
// Once that copy is open: gives the map and its scripts the name and starts the undo history there, so Undo never
// reaches back into the template or renames the map back. The New Map window and Home both call it.
Status begin_map_from_template(EditorController&, std::string_view new_map_name);

// Where templates are kept and where new maps from them go; tests point both at a scratch folder.
std::filesystem::path user_templates_dir();
std::filesystem::path new_maps_dir();
// Windows' own answer for the Documents folder, which OneDrive may have moved; the ECHO_APP_DATA folder when that is set.
std::filesystem::path documents_dir();
// Every folder the user's maps may lie in: new_maps_dir(), the usual place, and where older editors put them.
std::vector<std::filesystem::path> maps_folders();
// The folder the user keeps maps in, once they saved one; the settings file remembers it.
void                         set_maps_home(std::filesystem::path);
const std::filesystem::path& maps_home();
// Where a map saved as `picked` goes: <folder>/<name>/<name>.emk2, so what is kept beside a map stays with it. A taken
// folder gives name_2, name_3...; a file that exists, or one picked in a folder of its own name, stays as picked.
std::filesystem::path own_folder_file(const std::filesystem::path& picked);
bool                  in_own_folder(const std::filesystem::path& project);
void                  set_user_template_roots_for_tests(std::filesystem::path templates, std::filesystem::path maps);

// The sidecar rule: every file and folder beside `project` whose name starts with "<project stem>.", except its
// autosave and its bake cache `<project>.bake` (gigabytes the next Bake rebuilds).
std::vector<std::filesystem::path> project_sidecars(const std::filesystem::path& project);

// Must-fail switch for templates5_tests: copy a fixed list of sidecars instead of the rule.
inline bool g_template_mutant_sidecar_list = false;
// Must-fail switch for templates5_tests: the bake cache counts as a sidecar.
inline bool g_template_mutant_copy_bake = false;
// Must-fail switch for templates5_tests: a suffixed folder keeps the typed name on its project file.
inline bool g_template_mutant_file_keeps_typed_name = false;
// Must-fail switch for newmap6_tests: copy every file in the map's folder, game files a user left there included.
inline bool g_template_mutant_copy_folder = false;
// Must-fail switch for newmap6_tests: begin_map_from_template keeps the history (the old Home behaviour).
inline bool g_template_mutant_keep_history = false;
// Must-fail switch for material_layers_tests: a template copies a store still arriving as it stands, marker and all.
inline bool g_template_mutant_copy_store_raw = false;

}  // namespace echo::ui

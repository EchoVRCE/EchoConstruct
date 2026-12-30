#pragma once
// What the open map changes against the game level or New map template it started from (persist/map_changes.hpp).
// The base is made again from this PC's own game files, never read from the project.
//
// comparison_of runs on the UI thread and copies what it needs, as an autosave does. The rest is for a worker:
//     app_async([request = std::move(request.value()), kept] { return changes_of_map(request, kept); })
#include <filesystem>
#include <memory>
#include <string>

#include <echo/persistence/map_changes.hpp>
#include <ui/controller.hpp>

namespace echo::ui {

struct MapBase {
    std::string                   made_from;   // everything the base depends on: the same text gives the same base
    persist::MapContent           content;
    EditorSession::LightingRecord lighting;
    model::mode::ModeSpec         mode;
};

struct MapComparison {
    persist::MapContent              map;
    std::string                      source;    // "template:<key>" or a game level's name
    std::string                      base_name;   // a template: the map name it is built under
    std::filesystem::path            corpus;
    std::filesystem::path            templates;
    std::shared_ptr<const NameTable> names;
    EditOps                          ops;       // how the editor deletes and adds: a template is built with them
};

struct MapChanges {
    std::shared_ptr<const MapBase>   base;     // hand it to the next call, which then skips making it
    std::vector<persist::OtherLevel> others;   // the levels the map's added kits are from, opened from this PC's game
    persist::ChangeList              list;
};

// Refuses what a list doesn't cover, by name: edited game rules, edited game files, and a level opened from Quest data.
// Finished lighting is left out and named in an Info diagnostic. The map's own sounds aren't in the list: a caller that
// writes it down keeps them itself (changes_file.hpp).
Result<MapComparison> comparison_of(const EditorController&, EditOps ops, std::filesystem::path templates);

Result<std::shared_ptr<const MapBase>> make_map_base(const MapComparison&);
// `kept` when it is the base `request` needs, else a new one.
Result<std::shared_ptr<const MapBase>> map_base_for(const MapComparison& request, std::shared_ptr<const MapBase> kept);
// The file of the New map template `key`, which may be a starter's; it may be missing.
std::filesystem::path                  template_file(const std::filesystem::path& templates, const std::string& key);
// The game levels `now` has kits of and `base` hasn't, by name; and those levels as the game has them.
std::vector<std::string>                 levels_of_added_kits(const persist::MapContent& base, const persist::MapContent& now);
Result<std::vector<persist::OtherLevel>> open_other_levels(const MapComparison&, std::span<const std::string> names);
Result<MapChanges>                     changes_of_map(const MapComparison&, std::shared_ptr<const MapBase> kept = nullptr);

}  // namespace echo::ui

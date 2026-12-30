#pragma once
// Everything a project is made of, and what a file of the map's changes (changes_file.hpp) does with it. A part added to a
// project belongs in this list too: map_changes_tests fails until it is there.
#include <span>
#include <string_view>

namespace echo::ui {

enum class PartPlace : unsigned char {
    Section,    // of the project file, by its number
    Document,   // a member of model::Document, in order
    Settings,   // of persist::ProjectSettings
    Content,    // of persist::MapContent, besides those two
    Beside,     // a file or folder next to the project, by what follows the project's name
};
struct ProjectPart {
    PartPlace        place{};
    std::string_view name;
    std::string_view left_out;   // why the changes file doesn't hold it; empty: it does
    bool             own_work{};   // left out, and something the user made: the writer says so when the map has it
    bool             with_save{};  // written from the open map by Save, Save as and the autosave alike; the other files
                                   // beside a map are written at once when they change, and copied by Save as
};
std::span<const ProjectPart> project_parts();
const ProjectPart*           find_project_part(PartPlace, std::string_view name);

}  // namespace echo::ui

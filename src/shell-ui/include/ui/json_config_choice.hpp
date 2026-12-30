#pragma once

// JSON settings (CJsonConfigCR): the settings files an object's row can load, and the switch between them.
// W5-COMPONENTS owns this seam; W5-CARDS draws it through shell::draw_json_config_picker.

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::ui {

class EditorController;

struct JsonConfigOption {
    u64         resource{};
    std::string label;          // the file's name, never "#<id>"
    std::string from;           // "This map", "From r14_glb_global_mp", ...
    bool        project_copy{};  // a file no stock level registers: the map's own
    // appended (W5-COMPONENTS)
    std::string unavailable;    // empty: selectable; else why not, shown on the disabled item
    bool        current{};      // a selected object's row loads it now
};

// The current files first, then this map's own files, then the stock files of the levels the map loads under
// (r14_glb_global_root, r14_glb_global_mp, the parent), then every other stock level's files, listed but disabled:
// the game does not load them for this map. The stock part is cached by the corpus path.
std::vector<JsonConfigOption> json_config_options(const EditorController&, std::span<const ActorId>);

// Points every CJsonConfigCR row of every given object at `resource`: one undo step for all.
Status set_json_config(EditorController&, std::span<const ActorId>, u64 resource);

// "Make my copy...": the one settings file the objects load becomes the map's own file, named "<file> (my copy)"
// and keyed by keys::override_alias(map, file), as one undo step: the copy's text (a file edit, saved in
// <project>.files; the game install is never written), every row re-pointed to it, and its derived_from mark.
// Export ships the copy as a duplicate of the game's file, never its bytes. A copy made before is reused, and a
// file that is already the map's own is not copied again (Info). Refuses JSON.COPY.NO_ROW, .SEVERAL (objects
// loading different files, named), .NO_STOCK (the game's file did not read, named) and .NAME_TAKEN.
Status make_json_config_copy(EditorController&, std::span<const ActorId>);
// Why Make my copy is unavailable for these objects (the picker disables it with this), empty when it can run.
std::string json_copy_unavailable(const std::vector<JsonConfigOption>& options);
// The settings files Make my copy made: the mark is the derived_from of the copy keyed `resource`, or nullptr.
const model::DerivedMark* json_copy_mark(const model::Document&, u64 resource);

// Test-only: "id-labels" labels every option "#<hex id>"; "copy-not-built" refuses Make my copy as before W6;
// "copy-bytes" leaves the copy's derived_from mark out of the step.
void set_json_mutant(std::string_view mutant);

}  // namespace echo::ui

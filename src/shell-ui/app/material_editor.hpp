#pragma once
// MATED P6 (frozen by seam S0): the one Material Editor window. Design: section 4.6.
#include <ui/material_api.hpp>
#include <ui/material_schema.hpp>

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace echo::shell {
struct Shell;
void open_material_editor(Shell&, ResourceId material);
void open_material_layers(Shell&, ResourceId material);
// The Materials window (materials_window.cpp) and what it is made of.
void draw_object_materials(Shell&);      // material_panel.cpp: every material of the selected objects with all its settings
// Puts a new material that looks like `from` on the selected objects where they wear `worn`, in one undo step, and opens it.
void make_own_for_selected(Shell&, const ui::MaterialSource& from, u64 worn, std::string label, codecs::EditScope, bool open_layers);
// A button that puts this material on the selected objects; it asks in place of which one when they wear several.
void draw_put_on_selected(Shell&, const ui::MaterialSummary&);
void draw_material_settings(Shell&);   // material_editor.cpp: every setting of the shown material but its layers
void draw_paint_layers(Shell&);          // bar_paint.cpp: its layers, with their buttons
// material_list.cpp: this map's materials as pictures or a table. Returns the one just picked or made.
std::optional<ResourceId> draw_map_materials(Shell&, ResourceId shown);
// The selected objects' materials are being looked at or changed, so they are drawn as they are, with a line around them.
void use_materials_window();             // while the Materials window is drawn
void use_selected_materials(Shell&);     // until something else is selected
bool materials_in_use(const Shell&);
bool materials_even_light();             // the user's choice in the Materials window: a plain light instead of the map's
void set_materials_even_light(bool);
bool selection_in_even_light();          // that choice, while the window is drawn
void tick_material_edits(Shell&);     // once a frame: ends drags whose field is gone, lands finished pictures
// The material that is shown, its layers and the saved lists: one state for the whole editor.
struct MaterialEditorUi;
class RecipeSink;
MaterialEditorUi& material_editor_state();
RecipeSink* recipe_sink(Shell&);            // null while there is no renderer: a picture's layers can't be drawn then
std::filesystem::path pick_image_file();    // empty when the user cancels
void export_material_file(Shell&, ResourceId material);
void import_material_file(Shell&);
struct MaterialEditorTrace {
    std::vector<std::string> controls, quest_marks, sections;
    std::size_t allocations{};
};
void set_material_editor_trace(MaterialEditorTrace*);   // tests only
// Tests only: the schema the window draws (null restores ui::material_schema).
void set_material_editor_schema_source(ui::MaterialSchema (*)(const ui::MaterialGraph&));
}  // namespace echo::shell

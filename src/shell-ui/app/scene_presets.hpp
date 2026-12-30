#pragma once

#include <string_view>
#include <vector>

#include <ui/scene_groups.hpp>

#include "shell.hpp"

namespace echo::shell {

enum class ScenePreset : u8 { All, GameplayOnly, Lights, Sounds };   // append only
void        set_scene_preset(Shell&, ScenePreset);   // sets the Scene list's role filter; All clears it
ScenePreset scene_preset(const Shell&);

// W2 SCENE, added after the seam.
inline bool g_mutant_preset_ignored = false;   // must-fail: the role filter keeps every object

// The Scene list's material filter; 0 shows any material. A new document clears it.
void set_scene_material(Shell&, u64 material);
u64  scene_material(const Shell&);
// True when the preset or the material filter narrows the Scene list.
bool scene_narrowed(const Shell&);
// Whether the narrowed Scene list keeps actor `index`: its roles match the preset and it draws the material.
bool scene_filter_keeps(Shell&, u32 index);
std::string scene_material_name(Shell&, u64 material);

// The Edit menu's and the Scene right-click's group items (hierarchy_panel.cpp draws them).
void group_selection(Shell&);     // Ctrl+G
void ungroup_selection(Shell&);   // Ctrl+Shift+G: every group a selected object is in
bool selection_grouped(Shell&);
void select_group(Shell&, std::string_view name);
void select_similar(Shell&, ui::SimilarBy);
void draw_scene_group_items(Shell&);
void handle_scene_keys(Shell&);   // keymap.cpp, after the command keys

}  // namespace echo::shell

#pragma once
#include <vector>

#include <ui/shell_layout.hpp>

namespace echo::shell {

struct Shell;

// The right-click menu of what is selected, the same in the map and in the Scene list (UX.md section 5).
void object_menu_entries(Shell&, std::vector<MenuEntry>& out);
// The number the assistant and the reports call the picked object by.
void copy_object_id(Shell&);
void close_all_folders(Shell&);
// The Scene list without its folders: every object under its kind.
void toggle_group_by_type(Shell&);

// Asks for a name and keeps the selected objects in Library > Mine (library_part.cpp).
void save_own_piece(Shell&);

}  // namespace echo::shell

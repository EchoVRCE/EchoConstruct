#pragma once
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "add_catalog.hpp"

namespace echo::shell {

// One category of kAddCatalog, in the order of its first row; add_group_items gives its rows in table order, so a
// row appended to the table for an earlier category still shows in that category.
struct AddGroup {
    std::string_view name;
    u8               first{};   // [first, end) of the grouped rows add_group_items reads
    u8               end{};
};
std::span<const AddGroup> add_groups();
std::span<const AddItem>  add_group_items(const AddGroup&);
bool add_row_listed(AddItem);           // the menu, the popover and its search show the row

const char* add_menu_label(AddItem);              // "<icon>  <label>", built once
const char* add_disabled_reason(Shell&, AddItem);   // null while the row can run
void        add_row_tooltip(Shell&, AddItem);       // the reason when the hovered row is disabled
// A Submenu row's choices (stock kiosks by level, ambient sounds, object templates), as menu items.
void draw_add_choices(Shell&, AddItem, const AddPlace&);
// Draws one catalog row as a menu item, or as a submenu of its choices; true when a Direct or Library row ran.
bool draw_add_row(Shell&, AddItem, const AddPlace&);
void set_add_category(AddItem);       // the popover shows that row's category

// What --selftest-add reads: the last popover frame.
struct AddPopupStats {
    int  frame{-1};
    int  rows_drawn{};
    bool open{};
};
// Where the popover last drew a registered row, clipped to its window, for a GUI selftest to click. Looked up by
// AddRow::key; nullopt when the row was never drawn or was scrolled out of view.
struct AddRowRect {
    int   frame{-1};
    float min_x{}, min_y{}, max_x{}, max_y{};
};
bool                      click_rect_recording();
void                      record_click_rect(std::string key);  // the last item's rectangle, clipped to its window

}  // namespace echo::shell

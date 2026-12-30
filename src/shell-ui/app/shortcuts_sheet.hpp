#pragma once
#include <span>
#include <string>
#include <string_view>

#include <echo/foundation/primitives.hpp>

namespace echo::shell {

struct Shell;
enum class Command : u8;

// Help > Keyboard Shortcuts: generated from command_table() with the user's own bindings, plus the keys panels and
// the viewport read themselves. Rebuilt each time it opens, never per frame.
struct SheetRow {
    std::string_view section;   // "File", "Edit", "View", ... ; "Viewport and panels" for the local keys
    std::string_view icon;
    std::string_view label;
    std::string      keys;
    bool             is_command{};
    Command          command{};
};
// The commands in groups, as the sheet and Settings > Keys list them.
struct ShortcutGroup {
    std::string_view key_prefix;
    std::string_view name;
};
std::span<const ShortcutGroup> shortcut_groups();
std::size_t                    shortcut_group_of(std::string_view text_key);   // an index into shortcut_groups()

void                         rebuild_shortcut_sheet();
void                         open_shortcuts_sheet();
bool                         shortcuts_sheet_open();
void                         draw_shortcuts_sheet(Shell&);

}  // namespace echo::shell

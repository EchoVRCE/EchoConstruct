#pragma once
#include <cstddef>
#include <span>
#include <string_view>

// What --selftest-polish reads back from the top bar, the Build toolbar, the Ctrl+K results and the Shortcuts list.
namespace echo::shell::polish_probe {

struct TopBar {
    bool search_drawn{};   // the Ctrl+K field, in the last top bar drawn
    bool menu_open{};      // the app menu popup was open in the last top bar drawn
};
struct BuildTools {
    bool collision{};   // Collision view, in the last mode toolbar drawn
    bool duplicate{};
    bool del{};
};
struct ShortcutRow {
    std::string_view icon;   // "" for a local key
    std::string_view label;
    std::string_view keys;
};

// Every row of Help > Keyboard Shortcuts: the Command table's keys, then the keys panels and tools handle themselves.
std::span<const ShortcutRow> shortcut_rows();

// Must-fails: the top bar hides Search without a level; any Alt release opens the menu; no Collision view on the
// Build toolbar; the Shortcuts list leaves out the panel-local keys.
inline bool g_mutant_search_needs_level = false;
inline bool g_mutant_alt_any_release = false;
inline bool g_mutant_no_collision_tool = false;
inline bool g_mutant_no_local_keys = false;

}  // namespace echo::shell::polish_probe

#pragma once
// Commands a packet adds from its own file, without a row in the Command enum (WAVE7 5.3 item 4). A file in
// src/shell-ui/app defines one `const ExtCommandRegistration name{{"id", "menu", "label", "shortcut", "parity", ...}};`
// per command, the five texts as literals: agent_parity_tests reads them from the source.
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::shell {

struct Shell;

struct ExtCommand {
    std::string_view id;        // "select.inverse"; stable
    std::string_view menu;      // "File", "Edit", "Edit/Select", "View", "View/Debug", "Gameplay", "Graph"
    std::string_view label;     // real words
    std::string_view shortcut;  // "" or e.g. "Ctrl+I"; a chord a built-in command holds is refused
    std::string_view parity;    // "op:select.inverse" | "kind:ruler" | "view:<why the agent has no use for it>"
    bool        (*run)(Shell&);
    std::string (*unavailable)(const Shell&);   // "" = enabled; otherwise greyed, with this text as the tooltip
    bool        (*checked)(const Shell&);       // nullptr = not a toggle
};

struct ExtCommandRegistration {
    explicit ExtCommandRegistration(const ExtCommand&);
};

// The accepted commands, ordered by menu and then by registration. A refused registration is left out and named
// by ext_command_problems().
std::span<const ExtCommand> ext_commands();
std::vector<std::string>    ext_command_problems();
// What the registry would leave out of `commands`, registered in this order: one line per refused command, with
// its id and the reason. w7_seam_tests runs every registration in the sources through it.
std::vector<std::string>    ext_command_refusals(std::span<const ExtCommand> commands);

// An accepted command as the command palette lists it. `shortcut` is "" when it has no key.
struct ExtPaletteRow {
    const char*       label;
    const char*       shortcut;
    const ExtCommand* command;
};
std::span<const ExtPaletteRow> ext_palette_rows();   // in ext_commands() order; valid until the next registration
// How many items draw_ext_menu_items(menu) draws, the ones in its submenus included.
std::size_t ext_menu_item_count(std::string_view menu);

void draw_ext_menu_items(Shell&, std::string_view menu);   // menus.cpp: at the end of each named menu
bool run_ext_shortcuts(Shell&);                            // true when a command ran
void run_registered(Shell&, std::string_view id);          // search_box.cpp: runs it, or says why it can't

// w7_seam_tests' must-fail arms: "ext-menu-draws-unregistered", "ext-chord-unchecked", "ext-palette-omits-commands",
// "ext-id-unchecked"; "" turns them off.
void set_ext_command_mutant(std::string_view arm);

}  // namespace echo::shell

#pragma once
// The GUI-to-assistant parity table (ops_project.cpp): every Command in commands.hpp maps to an op, read kind,
// registry kind, job, editor-only view state or a ranked gap. agent_parity_tests fails on an unmapped command.
#include <string>
#include <string_view>
#include <vector>

namespace echo::agent {

extern bool g_mutant_parity_drops_duplicate;     // must-fail arm: forgets the Duplicate row
extern bool g_mutant_parity_drops_copy_button;   // must-fail arm: forgets the screens page's "Copy this button" row
extern bool g_mutant_parity_drops_volumetric_rows;   // must-fail arm: forgets the volumetric card's Duplicate and Delete rows
extern bool g_mutant_parity_drops_arrange_rows;      // must-fail arm: forgets the Arrange menu's rows

// A table path names something real: op:, read: and kind: are registered; job: is an ec_job kind (words after the
// kind are its options); view: and gap: carry a reason.
bool parity_path_registered(std::string_view path);

struct GuiSource {
    std::string file;   // relative to src/shell-ui/app, '/' separated
    std::string text;
};

// The panels' literal Button/MenuItem labels against the GUI action table (gui_actions.cpp): one line per label without
// a row, per row whose label is gone (for a field row: gone from its file's string literals), and per row target that
// is not registered.
std::vector<std::string> gui_action_gaps(const std::vector<GuiSource>& sources);

// The table rows still mapped to gap:, as "<file> \"<label>\": <reason>".
std::vector<std::string> gui_open_actions();

// One line per command without a mapping, or whose mapping names something that is not registered.
std::vector<std::string> gui_parity_gaps(std::string_view commands_source);

}  // namespace echo::agent

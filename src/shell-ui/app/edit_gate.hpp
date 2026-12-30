#pragma once
// Whether the open map can be edited now, which commands and panels work with no map, and work that waits for an
// editable map (WAVE5 3.2, carried by WAVE6 4.2 S0; W6-UI implements it). Until then: always available, and a
// queued action runs at once.
#include <functional>
#include <string>
#include <string_view>

#include <echo/foundation/primitives.hpp>

#include "commands.hpp"

namespace echo::shell {

struct Shell;

// nullptr = the open map can be edited now; else the plain reason ("Open a map to edit it.",
// "The assistant is applying changes..."). O(1): session and agent flags only, never a scan.
const char* edit_unavailable_reason(const Shell&);
// Default-deny: every command needs an editable map unless data/ui/commands_without_level.tsv lists its
// CommandInfo::text_key (New map, Open, Exit, Preferences, Search, Help, ...). nullptr = runnable now.
const char* command_unavailable_reason(const Shell&, Command);
// Default-deny: every panel shows the "Open a map" empty state with no map unless data/ui/panels_without_level.tsv
// lists its PanelSpec id (Home, Library, Settings, Assets, Help, ...). Both tables are loaded once at start; an
// unknown key is a startup diagnostic.
bool panel_works_without_level(std::string_view panel_id);

// W6-UI additions; the declarations above are WAVE5 3.2's and stay as they are.
struct PanelSpec;

enum class PanelHost : unsigned char { Body, EmptyState, DisabledBody };
// What the dock host draws for a panel this frame: its body; the "Open a map" empty state (no map, panel not in
// panels_without_level.tsv); or its body disabled under the assistant's banner while the assistant applies changes.
PanelHost panel_host(const Shell&, std::string_view panel_id);
// The dock host's one call per visible panel, between Begin and End: draws what panel_host says.
void draw_panel_contents(Shell&, const PanelSpec&);
// Once per frame: drops queued work whose map closed (a neutral note), runs work that became ready, draws the
// waiting chips, and logs the tables' startup errors once.
void tick_edit_queue(Shell&);

}  // namespace echo::shell

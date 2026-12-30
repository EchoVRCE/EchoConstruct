#pragma once
#include <echo/foundation/primitives.hpp>

namespace echo::shell {

struct Shell;

// The workspace presets of the new frame: each is a set of open and focused panels plus a toolbar, never a lock.
enum class UiMode : u8 { Build, Light, Script, Screens, Gamemode, Publish };
inline constexpr int kUiModeCount = 6;

using ModeMask = u8;
constexpr ModeMask mode_bit(UiMode mode) { return static_cast<ModeMask>(1u << static_cast<u8>(mode)); }
inline constexpr ModeMask kAllModes = (1u << kUiModeCount) - 1;

const char* ui_mode_name(UiMode);   // "build", "light", ...: the settings file's spelling

UiMode ui_mode(const Shell&);
// New frame: saves the outgoing mode's open panels, closes those the incoming mode excludes (unless the user opened
// them in the outgoing mode), opens the incoming mode's saved or default set and focuses its focus_in panels.
// Classic: opens and focuses the incoming mode's panels and closes nothing.
void set_ui_mode(Shell&, UiMode);
// The frame this run draws: chosen once at startup (settings ui_frame or --ui), it changes only on restart.
bool new_frame();
void set_new_frame(bool);   // app_main, before the first frame
// The six-page layout (shell_layout.hpp). Off unless the editor starts with `--layout new`.
bool new_layout();
void set_new_layout(bool);   // app_main, before the first frame

using ModeToolbar = void (*)(Shell&);
struct ModeToolbarRegistration {
    ModeToolbarRegistration(UiMode, ModeToolbar);
};
ModeToolbar mode_toolbar(UiMode);   // null until a packet registers that mode's toolbar
// mode_toolbars.cpp: the Undo and Redo tools, for a mode toolbar of its own; disabled with `no_level` when set.
void draw_history_tools(Shell&, const char* no_level);

// Called at the end of every set_ui_mode, after the incoming mode's panels are open; `from` may equal `to`.
using ModeChangeHook = void (*)(Shell&, UiMode from, UiMode to);
struct ModeChangeRegistration {
    explicit ModeChangeRegistration(ModeChangeHook);
};

}  // namespace echo::shell

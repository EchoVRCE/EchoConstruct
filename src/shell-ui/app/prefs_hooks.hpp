#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <imgui.h>

#include <echo/foundation/primitives.hpp>

#include "mouse_prefs.hpp"

namespace echo::shell {

struct Shell;
struct CommandInfo;
enum class Command : u8;
enum class UiFrame : u8;

enum class PrefSection : u8 { Game, PlayExport, Bake, Compiler, Agents, Camera, Interface, Keys, Experimental };
// Opens Preferences scrolled to `section` (a section the page has no heading for opens at its nearest one).
void open_preferences(Shell&, PrefSection);
void open_level_settings(Shell&);

// Preferences > Interface > Layout and View > Layout: saved at once, used from the next start.
void set_ui_frame_setting(Shell&, UiFrame);
bool ui_frame_restart_pending(const Shell&);
// Every frame: publishes the layout setting for the assistant and applies the change it asked for.
void follow_preferences(Shell&);

// Must-fail switches for the menu selftest's Home and Layout checks.
inline bool g_mutant_layout_unsaved = false;          // the layout setting changes but is not written to the file
inline bool g_mutant_prefs_ignore_section = false;    // open_preferences opens at the top whatever section it is given

// Preferences > Interface: text size, colours and the mouse.
enum class Palette : u8 { Standard, ColourBlind };
inline constexpr std::array<u16, 4> kTextPercents{100, 115, 130, 150};   // 100: the 13 px design size
struct ThemeOptions {
    u16     text_percent = 100;
    Palette palette = Palette::Standard;
    bool    high_contrast = false;
    bool    operator==(const ThemeOptions&) const = default;
};
struct InterfacePrefs {
    ThemeOptions theme;
    MousePrefs   mouse;
};
inline constexpr float kMinMouseSpeed = 0.25f;
inline constexpr float kMaxMouseSpeed = 4.f;

// The colours Preferences > Interface switches between; theme.hpp's tok:: variables take them (set_theme_options).
namespace tok {
inline constexpr ImU32 rgb(std::uint32_t hex) {
    return IM_COL32((hex >> 16) & 0xFF, (hex >> 8) & 0xFF, hex & 0xFF, 0xFF);
}

struct TonePair {
    ImU32 bg;
    ImU32 fg;
};
struct RolePalette {
    ImU32    ok, warn, error, axis_x, axis_y, axis_z, team_blue, team_orange;
    TonePair chip_ok, chip_warn, chip_error, banner_warn, banner_error;
};
inline constexpr RolePalette kStandardRoles{
    rgb(0x5FD38D), rgb(0xF2B33D), rgb(0xFF7A7A), rgb(0xFF6B6B), rgb(0x5FD38D), rgb(0x4C8DFF), rgb(0x4C8DFF), rgb(0xFF8A3D),
    {rgb(0x173226), rgb(0x9BE8BA)}, {rgb(0x3A2E12), rgb(0xF5D28A)}, {rgb(0x3D1E20), rgb(0xFFB3B3)},
    {rgb(0x2E2614), rgb(0xF5D28A)}, {rgb(0x331A1C), rgb(0xFFC2C2)}};
// Okabe-Ito hues lifted for the dark panels: ok, warn and error (and X, Y, Z) stay apart under deuteranopia and
// protanopia, where the stock green and red merge. The team colours were already blue and orange.
inline constexpr RolePalette kColourBlindRoles{
    rgb(0x2FC2A0), rgb(0xF0E442), rgb(0xE8743B), rgb(0xE8743B), rgb(0xF0E442), rgb(0x56A8FF), rgb(0x4C8DFF), rgb(0xFF8A3D),
    {rgb(0x10302A), rgb(0x8FE6CF)}, {rgb(0x37340F), rgb(0xF5EE9A)}, {rgb(0x3A2214), rgb(0xF5B48F)},
    {rgb(0x2E2C12), rgb(0xF5EE9A)}, {rgb(0x33200F), rgb(0xF5B48F)}};
struct TextTones {
    ImU32 text, text_2, text_dim, text_faint, text_disabled, border, border_strong, border_field;
};
inline constexpr TextTones kStandardText{rgb(0xE6E8EC), rgb(0xC3C9D3), rgb(0x9BA3B0), rgb(0x8A93A1),
                                         rgb(0x7D8592), rgb(0x262B35), rgb(0x2F3542), rgb(0x2A2F3A)};
inline constexpr TextTones kHighContrastText{rgb(0xFFFFFF), rgb(0xE6E8EC), rgb(0xCDD2DA), rgb(0xBFC5CF),
                                             rgb(0xA3AAB6), rgb(0x4A5263), rgb(0x5C6577), rgb(0x556073)};
}  // namespace tok

// keymap_user.cpp keeps Interface and Keys in their own settings file, echo_editor_interface.ini: key=value lines,
// bindings as key.<CommandName>=<chord text>. A line this version does not understand is written back unchanged,
// so a saved preference is never lost.
std::filesystem::path interface_prefs_file();
const InterfacePrefs& interface_prefs();             // reads the file on first use
void                  set_interface_prefs(const InterfacePrefs&, bool save = true);   // false: a slider still moving
bool load_interface_prefs(const std::filesystem::path&);   // false: the file exists but cannot be read (it is then never written)
bool save_interface_prefs();                               // to the file last loaded; false: not written
std::string take_interface_prefs_notice();   // one Info about what the load or a save could not use; empty: nothing new

// Keys: a binding is checked against `table` (keymap.cpp's command_table()) with every user key applied.
struct KeyBindResult {
    bool                   ok{};
    std::optional<Command> taken_by;   // the command that already runs the chord
    std::string            refusal;    // why not, for the user
};
KeyBindResult bind_key(std::span<const CommandInfo> table, Command, ImGuiKeyChord);
void          unbind_key(Command);   // the command keeps no key
void          reset_key(Command);    // back to the stock key
void          reset_all_keys();
bool          key_is_user_bound(Command);
// The second stock key (Ctrl+Shift+Z for Redo) stops working once the user picks a key of their own.
ImGuiKeyChord effective_second_chord(Command, ImGuiKeyChord stock2);
// Applies the bindings the file holds, refusing any that collide; once, after the command table exists.
void resolve_key_bindings(std::span<const CommandInfo> table);
const char*                  reserved_chord_reason(ImGuiKeyChord);   // nullptr: the chord may be bound
std::optional<ImGuiKeyChord> parse_chord(std::string_view);          // chord_text's inverse; "None" is no key
std::string_view             command_name(Command);
std::optional<Command>       command_by_name(std::string_view);

inline bool        g_keys_mutant_allow_collision = false;   // keymap_user_tests --keys-mutant allow-collision
inline std::size_t g_key_lookups = 0;                       // binding entries effective_chord has read

// settings_panel.cpp: one Preferences row, so Setup draws the same Game files and Play and Export rows.
enum class PrefRow : u8;
void draw_preference_row(Shell&, PrefRow);

}  // namespace echo::shell

#pragma once

#include <functional>
#include <cstdint>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>

#include <imgui.h>
#include <lucide_icons.h>

#include "prefs_hooks.hpp"

namespace echo::shell {

// UI_DESIGN §3.1 tokens (the approved mockup palette). Every colour the shell draws comes from here.
// The role colours and the text and border tones are variables: Preferences > Interface swaps in the colour-blind
// palette and high contrast (set_theme_options). Read them where drawn; a copy kept in a static misses a change.
namespace tok {
inline constexpr ImU32 bg_base = rgb(0x0B0D11);
inline constexpr ImU32 empty_sky = rgb(0x2B3440);   // behind a map with no backdrop: dark objects stand off it
inline constexpr ImU32 bg_panel = rgb(0x13161C);
inline constexpr ImU32 bg_raised = rgb(0x1D2129);
inline constexpr ImU32 bg_hover = rgb(0x1F242D);
inline constexpr ImU32 bg_active = rgb(0x2A303B);
inline ImU32           border = kStandardText.border;
inline ImU32           text = kStandardText.text;
inline ImU32           text_dim = kStandardText.text_dim;
inline ImU32           text_disabled = kStandardText.text_disabled;
inline constexpr ImU32 accent = rgb(0x5BC8F5);
inline constexpr ImU32 accent_hover = rgb(0x7FD4F7);
inline constexpr ImU32 accent_pressed = rgb(0x3FA9D6);
inline ImU32           ok = kStandardRoles.ok;
inline ImU32           warn = kStandardRoles.warn;
inline ImU32           error = kStandardRoles.error;
inline constexpr ImU32 info = rgb(0x5BC8F5);
inline ImU32           axis_x = kStandardRoles.axis_x;
inline ImU32           axis_y = kStandardRoles.axis_y;
inline ImU32           axis_z = kStandardRoles.axis_z;
inline ImU32           team_blue = kStandardRoles.team_blue;
inline ImU32           team_orange = kStandardRoles.team_orange;

inline constexpr ImU32 bg_app = rgb(0x0F1115);
inline constexpr ImU32 bg_toolbar = rgb(0x12151B);
inline constexpr ImU32 bg_pinned = rgb(0x151820);
inline constexpr ImU32 bg_card = rgb(0x171A21);
inline constexpr ImU32 bg_field = rgb(0x0F1115);
inline constexpr ImU32 bg_selected = rgb(0x1D3442);
inline ImU32           border_strong = kStandardText.border_strong;
inline ImU32           border_field = kStandardText.border_field;
inline constexpr ImU32 border_open = rgb(0x38404E);
inline ImU32           text_2 = kStandardText.text_2;
inline ImU32           text_faint = kStandardText.text_faint;
inline constexpr ImU32 on_accent = rgb(0x06212C);
inline constexpr ImU32 link = rgb(0x7FD4F7);
inline constexpr ImU32 selected_ring = rgb(0x3F6C85);
inline constexpr ImU32 toggle_off = rgb(0x2F3542);
inline constexpr ImU32 knob_off = rgb(0x9BA3B0);
inline constexpr ImU32 box_off = rgb(0x3A4250);   // a tick box or a round button with nothing in it
inline constexpr ImU32 box_hover = rgb(0x4A5365);

inline constexpr ImU32 graph_grid = rgb(0x1A1E26);
inline constexpr ImU32 graph_node_border = rgb(0x566075);
inline constexpr ImU32 wire_flow = rgb(0xE6E8EC);
inline constexpr ImU32 wire_value = rgb(0x9FB4DA);

inline constexpr TonePair chip_neutral{rgb(0x232833), rgb(0xC3C9D3)};
inline TonePair           chip_warn = kStandardRoles.chip_warn;
inline TonePair           chip_error = kStandardRoles.chip_error;
inline TonePair           chip_ok = kStandardRoles.chip_ok;
inline constexpr TonePair chip_accent{rgb(0x13303D), rgb(0x9FDDF7)};
inline TonePair           banner_warn = kStandardRoles.banner_warn;
inline TonePair           banner_error = kStandardRoles.banner_error;
inline constexpr TonePair banner_info{rgb(0x13252E), rgb(0xA9DDF3)};
}  // namespace tok

ImVec4 to_vec4(ImU32 colour);

struct Fonts {
    ImFont* ui{};       // Inter 13 + Lucide 16
    ImFont* title{};    // Inter SemiBold 13 + Lucide 16
    ImFont* status{};   // Inter 12 + Lucide 13
    ImFont* caption{};  // Inter SemiBold 11: card group labels
    ImFont* heading{};  // Inter SemiBold 15: logo, panel page headings
    ImFont* display{};  // Inter SemiBold 20: Preferences and Home page titles
    ImFont* mono{};     // JetBrains Mono 12
    ImFont* gizmo{};         // UI_GIZMOS §5.3: Lucide 18, only the gizmo icons
    ImFont* gizmo_large{};   // Lucide 27, for Icon size above 1.25
};

// Rebuilds the font atlas and the style for `dpi_scale` (1.0 = 96 dpi). Returns false and fills
// `error` when a font file is missing; the shell still runs on ImGui's built-in font.
// The Interface preferences' text size (`options`, the caller's interface_prefs().theme) scales the whole UI with the DPI.
bool apply_theme(const ThemeOptions& options, const std::filesystem::path& ui_dir, float dpi_scale, std::string& error);
const Fonts& fonts();
float ui_scale();

// Preferences > Interface: the colours change at once; the style and the text size follow at the next
// apply_pending_theme, which follow_preferences calls once a frame. Until the font atlas is rebuilt at that size
// (the next start or DPI change), the text is drawn scaled from the old atlas.
void                set_theme_options(const ThemeOptions&);
const ThemeOptions& theme_options();
void                apply_pending_theme();
bool                theme_fonts_stale();   // another text size, or a letter the atlas lacks: apply_theme again puts it right

// Raw values (numbers, symbols, hashes) in the mono face while the scope lives. Until kit::Font (UI-P1) lands;
// then its callers move to kit::PushFont.
struct MonoFont {
    MonoFont();
    ~MonoFont();
    MonoFont(const MonoFont&) = delete;
    MonoFont& operator=(const MonoFont&) = delete;
};

// UI strings, one table (data/ui/ui_text.tsv): key <TAB> text [<TAB> shortcut].
bool load_ui_text(const std::filesystem::path& file, std::string& error);
const char* ui_text(std::string_view key);
const char* ui_text_or(std::string_view key, const char* fallback);   // a missing key is not recorded
const char* ui_shortcut(std::string_view key);
// Keys asked for that the table lacks; the tooltip-coverage test reads this.
const std::set<std::string, std::less<>>& missing_ui_text();

// Shows the key's tooltip, with its shortcut dimmed, when the last item is hovered.
void item_tooltip(std::string_view key);
// The same, with the key's text passed through `fill` first, for a tip that names something read at run time.
void item_tooltip(std::string_view key, const std::function<std::string(std::string_view text)>& fill);

// A one-line centred hint for an empty panel.
void empty_hint(const char* icon, const char* text);

// Copying shown text. `colour` 0 keeps the current text colour.
class ClipboardData;   // ui_kit.hpp
void copy_to_clipboard(const ClipboardData& data);   // also shows "Copied" by the mouse for a moment
void draw_copied_note();                          // once per frame, after the panels
bool copy_menu_item(const char* label, const ClipboardData& data);
// Right-click "Copy" on the last item; a plain Text item has no id, so it needs `str_id`.
void copy_context_menu(std::string_view text, const char* str_id = nullptr);
// Looks like TextUnformatted, but click selects it all, Ctrl+C copies, and right-click offers Copy.
void copyable_text(const char* id, std::string_view text, ImU32 colour = 0);
// Wrapped text (a message, a refusal) that right-click copies whole.
void copyable_wrapped(const char* id, std::string_view text, ImU32 colour = 0);

}  // namespace echo::shell

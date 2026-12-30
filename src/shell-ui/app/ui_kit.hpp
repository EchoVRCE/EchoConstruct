#pragma once
// The component library (UI_DESIGN §3.4). Every panel draws its chrome through these, so they look and behave alike.
// The API is frozen: P1, P1B and P2a onward build on it.
//
// Action contract: only the ...Button and MenuItem functions run actions, and each takes its literal label first, so
// agent_parity's scan of `Button("` and `MenuItem("` sees every kit action. Toggle (a field edit), NavItem, ListRow
// (selection) and ChipLink (opens a view) never run one.
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <ostream>
#include <span>
#include <streambuf>
#include <string>
#include <utility>
#include <vector>

#include <imgui.h>

#include <echo/foundation/primitives.hpp>
#include <ui/clipboard_data.hpp>
#include <ui/names.hpp>

#include "kit_text.hpp"

namespace echo::shell {

struct PanelSpec;
}

namespace echo::shell::kit {

enum class Kind : std::uint8_t { Primary, Secondary, Tertiary /*link*/, Danger };
enum class Tone : std::uint8_t { Neutral, Ok, Warn, Error, Accent, Info };
enum class Size : u8 { Md, Sm };

// Logical px; pass through px() (panels.hpp) before use.
namespace size {
inline constexpr float top_bar_h = 48, toolbar_h = 42, drawer_strip_h = 34, status_h = 26, card_header_h = 32;
inline constexpr float button_h = 32, button_sm_h = 26, tool_h = 30, field_h = 26, row_h = 26, chip_h = 18;
inline constexpr float panel_pad = 10, card_gap = 6, group_gap = 10, label_col = 112, label_col_wide = 200;
inline constexpr float r_card = 8, r_field = 5, r_button = 6, r_chip = 9, r_popup = 10;
inline constexpr float space[] = {2, 4, 6, 8, 10, 12, 16, 24};
}  // namespace size

// Buttons. `tip_key` is a ui_text key (tooltip + shortcut). `disabled_reason` non-null => disabled, and the reason
// shows in the tooltip (and inline under the button when DisabledReason() is called after it).
bool Button(const ui::UserText& label, Kind = Kind::Secondary, Size = Size::Md, const ui::UserText& tip_key = nullptr,
            const ui::UserText& disabled_reason = nullptr);
// Only for: help ?, more ⋯, lock, dismiss ×, filter, search. The label's visible part is the tooltip without a tip_key.
bool IconButton(const ui::UserText& label, const ui::UserText& icon, const ui::UserText& tip_key = nullptr, bool on = false);
void DisabledReason(const ui::UserText& reason);
// Greys the controls inside it. While `disabled` is set the scope is one ImGui group, and hovering any control in
// it, a kit widget or raw ImGui, shows `why_tip_key`'s text (the innermost greyed scope's, once a frame).
// why_tip_key must not be empty.
void BeginDisabled(bool disabled, const ui::UserText& why_tip_key);
std::size_t refused_why_keys();   // greyed scopes begun with an empty why key: refused in every build, not only by IM_ASSERT
void SetClipboard(const ClipboardData& data);
void EndDisabled();

// An id's real name for display (ui::display_symbol against the open document): never hex.
std::string IdName(u64 id);
// ImGui::Combo over typed items: the same id, popup and return, and no runtime string reaches the list.
bool Combo(const ui::UserLabel& id_label, int* current_item, std::span<const ui::UserText> items,
           int popup_max_height_in_items = -1);
float ButtonWidth(const char* label, Kind = Kind::Secondary, Size = Size::Md);
// Right after a scrolling area begins: keeps its scroll bar's space free, so nothing moves when the bar appears.
void ReserveScrollbar();
// SameLine only when an item `width` wide still fits the row: past the window's edge an item is clipped and takes no clicks.
void SameLineIfFits(float width);

// Toolbars: labels never drop. Items that do not fit (by last frame's widths) move to "More ▾". The host calls its
// toolbar function a second time between BeginToolbarMore/EndToolbarMore; kit then draws only the overflowed items,
// as menu rows, so both passes run the same code and the same parity rows.
void BeginToolbar(const ui::UserText& id);
void EndToolbar();
bool BeginToolbarMore(const ui::UserText& id);
void EndToolbarMore();
enum class Tool : std::uint8_t { Plain, On, Primary };
bool ToolButton(const ui::UserText& label, const ui::UserText& icon, const ui::UserText& tip_key, Tool = Tool::Plain,
                const ui::UserText& disabled_reason = nullptr);
bool BeginToolMenu(const ui::UserText& label, const ui::UserText& icon, const ui::UserText& summary_chip = nullptr);
void EndToolMenu();   // only after BeginToolMenu returned true
void ToolDivider();
void ToolSpring();    // pushes the rest to the right edge
// Plain widgets inside a toolbar: one slot, placed on the strip's row and measured like a tool, so it moves to More
// when it does not fit. Outside a group, a plain widget after a tool starts a new row, below the strip's clip.
// A pinned group stays on the strip: the unpinned tools move to More first (a mode's own controls).
bool BeginToolGroup(const ui::UserText& id, bool pinned = false);
void EndToolGroup();   // only after BeginToolGroup returned true

// Segmented control (Local/World, Team, Applies to, Bake scope). Each segment is a literal SegmentButton.
bool BeginSegmented(const ui::UserText& id, Size = Size::Sm);
// badge > 0 draws that count in a red pill after the label (the drawer's Problems tab counts blocking problems).
bool SegmentButton(const ui::UserText& label, bool selected, const ui::UserText& disabled_reason = nullptr, int badge = 0);
void EndSegmented();
float SegmentWidth(const ui::UserText& label);   // what one segment adds to the control
// A switch: a field edit, true on the frame it flips. Text before "##" is drawn to its right.
bool Toggle(const ui::UserText& id, bool* value, const ui::UserText& disabled_reason = nullptr);
// One choice of a few, in kit colours. Same id and return as ImGui::RadioButton; the int form sets *value when pressed.
bool RadioButton(const ui::UserText& label, bool active);
bool RadioButton(const ui::UserText& label, int* value, int button_value);

// Menus and popups. Danger rows use Tone::Error.
bool MenuItem(const ui::UserText& label, const ui::UserText& shortcut = nullptr, bool selected = false, const EnabledIf& enabled = {},
              Tone tone = Tone::Neutral, const ui::UserText& trailing_hint = nullptr);
// A registered panel's menu entry: its icon and title come from the registration, never a second literal.
bool PanelMenuItem(const PanelSpec& panel, const EnabledIf& enabled = {});
// A list row that can be greyed.
bool Selectable(const ui::UserLabel& label, bool selected, const EnabledIf& enabled, SelectableFlags flags = {},
                const ImVec2& size = ImVec2(0, 0));

// Cards: one pattern everywhere (Inspector, Lighting, Game, Level, Preferences, Publish, Material).
struct CardOpts {
    ui::UserText icon{nullptr};
    ui::UserText summary{nullptr};   // chip shown when collapsed; the caller formats it into its own buffer
    Tone        summary_tone{Tone::Neutral};
    int         step{};      // >0: numbered step badge
    Tone        status{Tone::Neutral};
    ui::UserText status_text{nullptr};   // status chip: Ok "Done", Warn "Needs a look", Error "To fix"
    ui::UserText help_key{nullptr};      // non-null: "?" opens the Guide at this anchor (see help_requested)
    bool        more_menu{};     // draws "⋯"; fill it between BeginCardMenu/EndCardMenu
    bool        collapsible{true};
    bool        default_open{false};   // only the first time this card_id is seen
};
bool BeginCard(const ui::UserText& card_id /*stable, persisted*/, const ui::UserText& title, const CardOpts& = {});
bool BeginCardMenu();   // right after BeginCard when more_menu, open or not
void EndCardMenu();     // only after BeginCardMenu returned true
void EndCard();         // always call, open or not (like ImGui::End)
// A collapsing section in card colours, for lists of sections. ImGui's id and open state (not persisted like a card).
bool CollapsingHeader(const ui::UserText& label, ImGuiTreeNodeFlags flags = 0);
// The help anchor whose "?" was pressed this frame, or nullptr; the frame owner opens the Guide there.
const char* help_requested();
void GroupLabel(const ui::UserText& text);   // BEHAVIOUR, PHYSICS & COLLISION ...
void SubHeading(const ui::UserText& text);   // the one sub-heading inside a card body
void BeginBanner(Tone, const ui::UserText& text);   // put kit::Button("Fix") etc. between Begin and End
void EndBanner();
bool AdvancedFooter(const ui::UserText& id, int hidden_count);   // "▸ Advanced (n)"; returns open
bool RawFooter(const ui::UserText& id);                          // "▸ Raw data", one level deeper
void set_show_advanced_everywhere(bool on);              // Preferences › Interface

// Field tables: two columns, a fixed label width, the value fills. EndFields only when BeginFields returned true.
bool BeginFields(const ui::UserText& id, float label_w = 0 /*0 = size::label_col*/);
void EndFields();
void FieldLabel(const ui::UserText& label, const ui::UserText& tip_key = nullptr);   // then draw the value widget
void ReadOnlyValue(const ui::UserText& text, const ui::UserText& link_label = nullptr, bool* link_pressed = nullptr);

// Small pieces
void Chip(const ui::UserText& text, Tone = Tone::Neutral);
namespace detail {
void chip_formatted(Tone, const char* fmt, ...) IM_FMTARGS(2);
}
// Formats into a 128-byte stack buffer; the result passes the gate like any chip text.
template <class... Args>
void ChipF(Tone tone, const ui::UserText& fmt, Args... args) {
    detail::chip_formatted(tone, fmt.c_str(), args...);
}
bool ChipLink(const ui::UserText& id, const ui::UserText& text);          // opens a view only
void StatusDot(Tone);
void Badge(int count, Tone = Tone::Warn);
void EmptyState(const ui::UserText& icon, const ui::UserText& title, const ui::UserText& hint);   // either text may be nullptr
struct ListRowOpts {
    ui::UserText icon{nullptr};
    bool        dot{};
    Tone        dot_tone{Tone::Neutral};
    int         indent{};
    ui::UserText trailing{nullptr};
    bool        selected{};
};
bool ListRow(const ui::UserText& id, const ui::UserText& label, const ListRowOpts& = {});
// A Library tile; true on double-click (it places). IsItemClicked() after it reports a single click (it selects).
bool TileButton(const ui::UserText& label, ImTextureID thumb, const ui::UserText& name, bool selected);
void PageHeading(const ui::UserText& text);
bool NavItem(const ui::UserText& label, bool selected, const ui::UserText& trailing_chip = nullptr, Tone dot = Tone::Neutral);
bool SearchField(const ui::UserText& id, char* buf, std::size_t cap, const ui::UserText& hint, const ui::UserText& kbd = nullptr);
// A plain text field; the label's visible part is drawn right of the field, a "##id" label draws none.
bool TextInput(const ui::UserText& label, char* buf, std::size_t cap, const ui::UserText& hint = nullptr,
               ImGuiInputTextFlags flags = 0);
enum class StageState : std::uint8_t { Pending, Running, Done, Failed };
struct Stage {
    ui::UserText label{nullptr};
    StageState  state{StageState::Pending};
    float       fraction{};   // Running only: 0..1, shown as a percentage
};
// Typography for the plain text no component covers (status lines, logs, overlays). Pair every PushFont with PopFont.
enum class Font : u8 { Ui, Title, Status, Caption, Heading, Display, Mono };
void PushFont(Font);
void PopFont();

// File content for ByteView (FWR-78 Q2, FWR-93 M4). Only read_file_bytes() makes one, so the byte view draws what a
// file holds and never an id, a struct or a string.
class FileBytes {
public:
    std::span<const u8> bytes() const noexcept { return bytes_; }

private:
    explicit FileBytes(std::vector<u8> bytes) noexcept : bytes_(std::move(bytes)) {}
    friend Result<FileBytes> read_file_bytes(const std::filesystem::path&);
    std::vector<u8> bytes_;
};
// The file reader that makes FileBytes: fs_bytes::read_all_bytes, refused as it refuses.
Result<FileBytes> read_file_bytes(const std::filesystem::path&);
// The one byte-dump sink: per row the offset, 16 bytes in hex and their printable characters; only visible rows draw.
void ByteView(const FileBytes&);

// theme.cpp: registers the "EchoCards" ini handler (card and footer open state) before the ini is read.
void register_card_settings();

// Selftest probes (ui_kit_selftest.cpp).
namespace probe {
const char* last_why_disabled_tip();   // the BeginDisabled key whose tip showed most recently
int         card_state(const char* card_id);   // -1 unseen, 0 closed, 1 open
enum class Mutant : std::uint8_t { None, ChipAllocates /*Chip builds a 64-char std::string*/, Accent /*accent repainted*/ };
void        set_mutant(Mutant);
}  // namespace probe

}  // namespace echo::shell::kit

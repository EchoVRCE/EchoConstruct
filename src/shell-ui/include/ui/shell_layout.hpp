#pragma once
// The editor's one layout: the viewport, three fixed panels (Scene, Library, Details), one button
// bar, at most one window, and full-page editors. Every packet registers what it draws here and nothing docks.
// Only the app includes this header: it needs ImGui and the kit's gated text.
//
// Text: a `const char*` label is a literal in the user's words. Names read from a map go in a std::string and pass the
// kit's gate where they are drawn, so an id never shows. Tooltips are rows of data/ui/ui_text.d/ux6_p<N>.tsv.
// Every draw function runs once per frame on the main thread and must not walk all the map's objects.

#include <array>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <imgui.h>

#include <echo/foundation/primitives.hpp>
#include <ui/names.hpp>

#include "kit_text.hpp"

namespace echo::shell {

struct Shell;

// ---- The button bar and its dropdowns (button_bar.cpp)

enum class Bar : u8 { Map, Screen, Script, Paint, GameFile };   // one bar per page, no tabs
inline constexpr std::size_t kBarCount = 5;
inline constexpr std::size_t kMaxBarControls = 12;   // More included; on the Map bar also Finish lighting and its gear

// One row of a dropdown. It has no children, on purpose. An empty label draws a divider; a label with neither `run`
// nor `run_item` draws a small heading. A row with `checked` keeps the dropdown open when clicked.
struct MenuEntry {
    const char* icon{};
    std::string label;
    void        (*run)(Shell&){};
    const char* (*unavailable)(const Shell&){};   // why it is grey, in user words; nullptr or "" while it can run
    bool        (*checked)(const Shell&){};
    const char* shortcut{};   // command_shortcut_text(...) for a command, so a changed key shows
    const char* tip{};        // a ui_text key, or null
    // For a list made at run time (saved places, the last undo steps): called with `item` instead of `run`.
    void        (*run_item)(Shell&, u64 item){};
    u64         item{};
    // Draws a number or a slider at the row's right end, `field_width` wide at 100%. `run` is then only for the search.
    void        (*field)(Shell&){};
    float       field_width{};
    bool        new_column{};   // this row and those after it stand in a column of their own
};

// A button when `run` is set, a dropdown when `entries` is; never both. `id` is the button's identity and the ui_text
// key of its tooltip. Buttons are drawn by group, then order, with a line between groups. What doesn't fit moves into
// the bar's More dropdown: the button labelled "More", or one added when the bar has none. A dropdown that doesn't fit
// shows its rows in More under its own name, so More stays one level deep.
struct BarButton {
    const char* id{};
    Bar         bar{Bar::Map};
    int         group{};
    int         order{};
    const char* icon{};
    const char* label{};
    void        (*run)(Shell&){};
    void        (*entries)(Shell&, std::vector<MenuEntry>&){};   // called when the dropdown opens, not every frame
    const char* (*unavailable)(const Shell&){};
    bool        (*checked)(const Shell&){};
    std::string (*value)(const Shell&){};        // shown after the label: "Snap 0.25 m". Short, it is asked every frame
    const char* (*shortcut)(const Shell&){};     // for the tooltip and for its row in More
    // Instead of a button, a box `field_width` wide with the label under it. Its value needs a home in a dropdown too:
    // More has no row for it.
    void        (*field)(Shell&){};
    float       field_width{};
    bool        if_room{};   // shown only when every other button fits; not counted in kMaxBarControls
};
struct BarRegistration {
    explicit BarRegistration(const BarButton&);
};

// ---- The fixed panels (workspace_host.cpp)

// All the parts there are. A second registration of one part is refused, so no packet can add a panel. A part nobody
// registered draws nothing.
enum class Part : u8 { Scene, Library, Details, FinishLighting };   // P4, P4, P2, P3
inline constexpr std::size_t kPartCount = 4;
struct PartRegistration {
    // `draw` runs inside the part's own child window, header included. Details is asked only while something is
    // selected; with nothing selected the host draws Map settings. FinishLighting fills the box it is given, which
    // is about 275 px wide at 100% and narrower in a small window.
    PartRegistration(Part, void (*draw)(Shell&));
};

// One collapsing section of Details or Map settings: closed at first unless `open_first`, then as the user left it,
// also after a restart. `summary` shows on the header. When true, draw the body and call end_section(). open_details()
// opens and scrolls to it by `id`.
bool begin_section(const char* id, const ui::UserText& title, const ui::UserText& summary = nullptr, bool open_first = false);
void end_section();
// True once when open_details(id) asked for something that is not a section, such as the name box: focus it.
bool details_requested(std::string_view id);

// Map settings: the host draws the seven sections, in order, through begin_section.
struct MapSection {
    const char* id{};
    const char* title{};
    int         order{};
    std::string (*summary)(Shell&){};   // the answer on the closed header: "First to 10". Asked every frame: keep it cached
    void        (*body)(Shell&){};
};
inline constexpr std::size_t kMaxMapSections = 7;   // it must not grow an eighth
struct MapSectionRegistration {
    explicit MapSectionRegistration(const MapSection&);
};

// ---- The one window (window_host.cpp)

struct WindowSpec {
    const char* id{};
    const char* title{};
    ImVec2      size{720, 0};    // at 100%; height 0 fits the body. Never larger than the editor
    void        (*body)(Shell&){};     // scrolls when it is too tall
    void        (*footer)(Shell&){};   // stays at the bottom; null for none
    ImVec2      (*size_now)(const Shell&){};   // set: asked every frame instead of `size`
};
struct WindowRegistration {
    explicit WindowRegistration(const WindowSpec&);
};

void open_window(Shell&, std::string_view id, std::string_view page = {});   // replaces any open window
// Closes it, keeping a value still being typed. Work that must survive belongs to the packet, not to the window.
void close_window(Shell&);
bool window_is_open(std::string_view id = {});   // empty: any window
std::string_view window_page();                  // the page open_window asked for, or set_window_page since
void set_window_page(std::string_view page);     // a page button inside the window
bool dialog_is_open();   // a window, a question or a picker is up: the app's shortcuts and the viewport are off

// ---- The tool windows (tool_windows.cpp)
//
// Work areas that need room: they float over the map or dock beside it, all closed at first. One with the id of a
// WindowSpec takes its place: open_window(s, id) opens it, and without `body` it shows that window's body and footer.
// Inside a body window_page(), set_window_page() and close_window() mean this window. dialog_is_open() stays false.
// Key what a body shows on what changed: Shell::content_revision, or doc_revision only when it shows positions.

inline constexpr int kToolsHidden = -1, kToolsEdit = 0, kToolsMap = 1, kToolsCheck = 2;   // groups of the Window menu
inline constexpr int kToolsPanels = 3;   // Scene, Details and the Library: open from the start, part of the map's screen
inline constexpr std::size_t kMaxToolWindows = 15;   // in the menu

struct ToolWindow {
    const char* id{};
    const char* title{};
    const char* icon{};
    int         group{kToolsEdit};
    int         order{};
    ImVec2      size{620, 560};     // at 100%
    ImVec2      least{320, 240};
    void        (*body)(Shell&){};   // called only while it can be seen; with `workspace`, while no such page is open
    const char* workspace{};         // the pages with this WorkspaceSpec's bar live here while the window is open
    std::optional<Part> part;        // it is drawn here: the panels
    bool        needs_map{true};
    bool        beside_map{};        // its first opening docks it right of the map; else it floats
};
// Takes the place of the shell's own entry with the same id.
struct ToolWindowRegistration {
    explicit ToolWindowRegistration(const ToolWindow&);
};
void open_tool(Shell&, std::string_view id, std::string_view page = {});   // or brings it to the front
void close_tool(Shell&, std::string_view id);
bool tool_is_open(std::string_view id);
std::string_view focused_tool();   // the window the keys go to; "" for the main screen
void own_window_button(Shell&, std::string_view id);   // the small button in the cramped place
bool show_all_controls();   // sections and small folds start open: ImGuiTreeNodeFlags_DefaultOpen where a fold asks it
void set_show_all_controls(bool on);

namespace kit {
enum class Kind : std::uint8_t;
}

// Proof of a deliberate click on a button that named what it does. Only ConsentButton makes one.
class Consent {
    Consent() = default;
    friend std::optional<Consent> ConsentButton(const ui::UserText&, kit::Kind, std::string_view, const ui::UserText&);
};
// The yes to the assistant, or to something that leaves this PC. `shown` is everything the yes stands for. The button is
// grey until that was in view, unchanged, for half a second, and only a mouse click begun after that counts: no key, and
// not the second half of a double-click on the request before it.
inline constexpr double kConsentDelay = 0.5;
std::optional<Consent> ConsentButton(const ui::UserText& label, kit::Kind, std::string_view shown, const ui::UserText& why_not = nullptr);

// The one question dialog. It may sit on top of a window. Esc and the X press neither button.
struct AskSpec {
    std::string title;   // "Delete Cover crate?"
    std::string text;
    std::string yes{"OK"};
    std::string no{"Cancel"};
    bool        danger{};   // `yes` deletes something: it is red, and Enter doesn't press it
    std::optional<std::string> name;    // set: a text box with this in it ("Name this version")
    std::function<std::string(Shell&, const std::string& name)> refuse;   // why `name` can't be used, or ""
    std::function<void(Shell&, const std::string& name)>        on_yes;
    std::function<void(Shell&)>                                 on_no;    // "Don't save"; not called for Esc or the X
    std::function<void(Shell&)>                                 on_cancel;   // Esc or the X
    std::function<void(Shell&, const Consent&)>                 on_consent;  // set instead of on_yes: `yes` is a ConsentButton
    // What the yes stands for, as it is now. When it is no longer what it was at ask(), the question closes unanswered
    // and on_changed may ask again with what is there now.
    std::function<std::string(Shell&)> about;
    std::function<void(Shell&)>        on_changed;
};
void ask(Shell&, AskSpec);   // a second question waits for the first
bool question_is_open();     // a question or a picker, not a window

// The one picker: a search box over rows or picture tiles. The rows are read once, when it opens.
struct ChooseRow {
    u64         key{};
    std::string name;
    std::string where;    // small text after the name
    const char* icon{};
};
struct ChooseSpec {
    std::string title;   // "Pick a sound"
    std::string empty{"Nothing here yet."};
    std::vector<ChooseRow> rows;
    ImTextureID (*picture)(Shell&, u64 key){};   // set: tiles. Asked only for the tiles in view; 0 while it loads
    void        (*preview)(Shell&, u64 key){};   // set: a play button on each row (sounds)
    std::string browse;                          // set: a button at the bottom left ("Choose a file...")
    std::function<void(Shell&)>          on_browse;
    std::function<void(Shell&, u64 key)> on_pick;
};
void choose(Shell&, ChooseSpec);

// ---- Full-page editors (workspace_host.cpp)

struct WorkspaceSpec {
    const char* id{};
    const char* icon{};
    Bar         bar{Bar::Screen};   // not Bar::Map
    std::string (*title)(Shell&, u64 key){};   // the page's tab. "" when `key` is gone, which closes the page
    void        (*left)(Shell&, u64 key){};
    void        (*centre)(Shell&, u64 key){};
    void        (*details)(Shell&, u64 key){};
    bool        (*may_close)(Shell&, u64 key){};   // null: always. False keeps the page, after it ask()ed about unsaved work
    const char* left_name{};      // what the columns are called while they are folded
    const char* details_name{};
};
struct WorkspaceRegistration {
    explicit WorkspaceRegistration(const WorkspaceSpec&);
};

void open_workspace(Shell&, std::string_view id, u64 key);   // brings the page forward when it is already open
void close_workspace(Shell&, std::string_view id, u64 key);
void show_map(Shell&);   // "Back to map"; the page stays open as a tab
// The page in front. `id` is empty on the map.
struct OpenPage {
    std::string_view id;
    u64              key{};
};
OpenPage current_page();
Bar      current_bar();   // the bar of the page in front

// ---- Going places

// Back to the map with the asked section of the selected object open and in view. "" only shows Details.
void open_details(Shell&, std::string_view section = {});
void open_map_section(Shell&, std::string_view id);   // clears the selection first
// Details shows `draw` in place of Map settings until something is selected: a material picked in the Library. The
// caller clears the selection first. Null goes back to Map settings.
void show_in_details(Shell&, void (*draw)(Shell&));
// Shows the Library at `kind` ("props", "materials", ...). "" keeps the kind and puts the cursor in its search box.
void open_library(Shell&, std::string_view kind);
std::optional<std::string> take_library_request();   // P4's Library part reads it, once per request

// ---- Search

struct SearchRow {
    const char* icon{};
    std::string name;
    std::string where;   // "Map settings > Teams": the user learns the place
    void        (*run)(Shell&, u64){};
    u64         arg{};
    std::string also;    // found by these words too, which the row does not show: an object's name in the game
};
// Settings, objects and Library items. `rows` runs when the search box opens, not for every key typed.
struct SearchSource {
    explicit SearchSource(void (*rows)(Shell&, std::vector<SearchRow>&));
};
// Every row there is: the sources', then this page's buttons and every dropdown's rows. Running one that is grey says
// why. Valid until the next call.
void collect_search_rows(Shell&, std::vector<SearchRow>&);
// What else people call the row or kind of this name, from data/ui/search_words.tsv: " scoreboard jumbotron". Often empty.
std::string_view other_search_words(std::string_view name);

// ---- Messages in the viewport

// The result of the user's own action, for as long as it takes to read, or 30 seconds with a button. A lasting state belongs on its button.
void message(Shell&, std::string_view text, std::string_view button = {}, void (*run)(Shell&) = nullptr);
// With a second button, which stands before the first.
void message(Shell&, std::string_view text, std::string_view button, void (*run)(Shell&), std::string_view other, void (*run_other)(Shell&));
// Something went wrong. It stays until the user closes it, above any message. Several become one line with a count that
// opens the log.
void error_message(Shell&, std::string_view text, std::string_view button = {}, void (*run)(Shell&) = nullptr);
void drop_error_messages();
// What opening the open map found and repaired. It has its own place above any message, until the user closes it, has had
// the time to read it, or opens another map.
void opened_message(Shell&, std::string_view text);
// After an Undo from anywhere: the message with an Undo button speaks of an edit that is no longer the last one.
void drop_undo_offer();
void drop_message(std::string_view text);   // if that is what the message says
// A state that changes what the viewport shows, with the button that leaves it and maybe one that changes it. An empty
// text removes it.
void set_view_banner(Shell&, std::string_view text, std::string_view leave_label, void (*leave)(Shell&), std::string_view other_label = {},
                     void (*other)(Shell&) = nullptr);

// A job that borrows Details until it is done: a row, a mirror, a scatter (P1), cutting faces (P2).
// Enter applies, Esc cancels, and picking objects in the map is off meanwhile. Opening a page, or another job, cancels it.
struct DetailsTool {
    const char* title{};
    std::string (*banner)(Shell&){};        // over the viewport; null or "" for none
    void        (*draw)(Shell&){};
    std::string (*apply_label)(Shell&){};   // "Make 12 copies"; "" greys the button
    void        (*apply)(Shell&){};         // one undo step. The job is over when it returns
    void        (*cancel)(Shell&){};        // drops the preview
};
void take_details(Shell&, const DetailsTool&);
bool details_taken();
void leave_details(Shell&);   // cancels the job, as Esc does; nothing when there is none

// ---- Fields (fields.cpp): the only number and text boxes in the app
//
// Each draws one row: the label's visible part on the left, the box on the right. A "##id" label draws the box alone,
// as wide as the room or SetNextItemWidth. All return true once, when the value is final: that is the caller's one undo
// step. A typed value is final on Enter, Tab or a click anywhere else; Esc keeps the old one, and so does a box left
// as it was. Wrap repeated rows in PushID, and never key a box by the object it shows: ImGui must see one box.
//
// Dragging a number or a slider sideways: field_state() is Preview while the mouse is down, with the value so far in
// `edit`. A caller may show it live without an undo step, and must keep passing the value from before the drag as
// `shown`. Then comes one Final (the field returns true) or one Cancelled (put the old value back).

enum class FieldState : u8 { Idle, Preview, Final, Cancelled };
FieldState field_state();   // of the field drawn last

struct NumberSpec {
    double      min{1};
    double      max{0};         // min > max means no limit
    const char* unit{""};       // "m", "min", "%": shown in the box, optional when typing
    int         decimals{2};    // up to three are shown when these would hide something
    double      metres_per_unit{0};   // over 0: a Scale box, which also takes "3 m"
};

// What the user typed. "4", "-2" and "1.5+2.5" set. "+2", "-=2", "*2" and "/2" change each object's own value.
struct NumberEdit {
    enum class Op : u8 { Set, Add, Multiply } op{Op::Set};
    double value{};
    double min{1};   // the field's limits: each object stops at them
    double max{0};
    double on(double old) const;
};
std::optional<NumberEdit> read_number(std::string_view typed, const NumberSpec&);   // no ImGui in it. Empty: not a number

// `shown` empty draws "Mixed". The caller applies `edit.on(old)` to every selected object.
bool number_field(const ui::UserLabel&, std::optional<double> shown, const NumberSpec&, NumberEdit& edit);
// `axis` is the one that changed: 0 X, 1 Y, 2 Z. The second form is for Scale, where each axis has its own size.
bool xyz_field(const ui::UserLabel&, const std::array<std::optional<double>, 3>& shown, const NumberSpec&, int& axis, NumberEdit& edit);
bool xyz_field(const ui::UserLabel&, const std::array<std::optional<double>, 3>& shown, const std::array<NumberSpec, 3>&, int& axis,
               NumberEdit& edit);
// Needs limits. The box beside the slider types like number_field, so `edit` can also be relative.
bool slider_field(const ui::UserLabel&, std::optional<double> shown, const NumberSpec&, NumberEdit& edit);
bool switch_field(const ui::UserLabel&, std::optional<bool> shown, bool& now);   // a click on a mixed switch turns it on for all
// The list draws a line after the first `common` choices; 0 draws none.
bool choice_field(const ui::UserLabel&, std::span<const ui::UserText> choices, std::optional<int> shown, int& now, std::size_t common = 0);
// `value` changes only when it returns true. For a mixed text pass "" and the hint "Mixed". Over one line, Enter makes a
// new line and leaving the box keeps the text.
bool text_field(const ui::UserLabel&, std::string& value, kit::OptText hint = nullptr, int lines = 1);

// The caller turned a value down: `why` shows under the field drawn last until its next edit ("That name is taken.").
void refuse_field(std::string_view why);
// Undo calls it first: true when a refusal was showing, and then that Undo only clears it.
bool clear_field_refusal();

// ---- For the shell itself (P1). The other packets don't call these.

// `max_width` 0: as wide as the row. Draws the bar's buttons, then More for what doesn't fit.
void draw_button_bar(Shell&, Bar, float max_width = 0);
// The rows of an open popup: the right-click menu.
void draw_menu_entries(Shell&, std::span<const MenuEntry>);
// A small dropdown button outside the bar: File, Play's arrow, Camera, View options.
void draw_menu_button(Shell&, const char* id, const char* icon, const char* label, void (*entries)(Shell&, std::vector<MenuEntry>&));
// Opens that button's menu on the next frame, as a click does.
void open_button_menu(std::string_view id);

// For the layout check: every dropdown of the page in front, and one opened as a click does.
std::vector<std::string_view> dropdown_ids();
void open_dropdown(std::string_view id);

// What the layout needs from the files step B rewrites. Each draws inside a child window of its own.
struct LayoutHooks {
    void (*title_row)(Shell&){};   // top_bar.cpp; calls draw_page_tabs after Undo and Redo
    void (*viewport)(Shell&){};    // viewport_panel.cpp, corner menus included
    void (*status_row)(Shell&){};
};
void draw_layout(Shell&, const LayoutHooks&);   // the whole main window, the open window last
void draw_page_tabs(Shell&, float max_width = 0);   // the map's name, or the open pages as tabs
void draw_window_host(Shell&);                  // draw_layout calls it
void reset_layout();                            // View options > Reset layout: every window as at the first start
void close_all_workspaces(Shell&);              // another map was opened; may_close was settled by the save question
void register_layout_settings();                // before ImGui reads its ini file: open windows and sections

void draw_tool_windows(Shell&);                 // draw_layout calls it
void window_entries(Shell&, std::vector<MenuEntry>&);   // the Window menu
void reset_tools();                             // closes all but the panels and forgets their places. reset_layout calls it
void layout_shutting_down();                    // a normal exit: the next start opens the same windows

// What breaks the hard limits: a bar with too many controls, a repeated label or id, a part or window registered twice,
// an eighth map section. Empty in a good build; --selftest-ui-shell prints it.
std::vector<std::string> layout_problems();
namespace layout_detail {
void bar_problems(std::vector<std::string>& out);      // button_bar.cpp
void window_problems(std::vector<std::string>& out);   // window_host.cpp
void draw_dialog_notes(Shell&);   // workspace_host.cpp: the errors and message, at the top of the dialog in front
void draw_part(Shell&, Part);     // workspace_host.cpp
std::span<const MapSection> map_sections();
std::optional<Bar> workspace_bar(std::string_view id);
bool draw_window_pages(Shell&, Bar);   // the pages with this bar, in their window; false when there are none
const WindowSpec* window_spec(std::string_view id);   // window_host.cpp

// tool_windows.cpp
void tool_problems(std::vector<std::string>& out);
bool has_tool(std::string_view id);
bool big_window_is_open();
void draw_tools_over_window(Shell&);   // what was opened from it, called inside it
std::string_view tool_with_pages(Bar);   // "" when none hosts them
std::string_view keys_tool();     // as focused_tool(), but behind a dialog the window it was opened from
bool drawing_tool();              // a body runs now
std::string& drawn_tool_page();
void close_drawn_tool();
bool read_tool_line(const char* line);   // of the ini file
void write_tool_lines(ImGuiTextBuffer& out);
}

}  // namespace echo::shell

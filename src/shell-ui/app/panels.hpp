#pragma once
#include <ui/inspect.hpp>

#include <cmath>
#include <string_view>
#include <utility>
#include <vector>

#include <imgui.h>

#include "shell.hpp"
#include "theme.hpp"

namespace echo::shell {

// Opens the panels `layout` starts with and closes the rest (a panel that starts_closed stays closed).
void open_default_panels(PanelLayout layout);
// View > Layout: keeps the choice and rebuilds the dock with it on the next frame.
void set_panel_layout(Shell&, PanelLayout layout);

// Where a panel docks in the default layout. A panel that a saved layout has never seen docks here
// too, beside the panels already in that slot, so adding a panel never needs a Reset Layout.
// RightLower stacks under Right, so each right-side tab bar holds three titles that fit at 1920 px. A Floating
// panel docks nowhere: it opens as a window over the others.
enum class DockSlot : u8 { Left, Right, RightLower, Bottom, Centre, Floating };

// PanelSpec::frames: which frames give the panel a window.
inline constexpr u8 kClassicFrame = 1;
inline constexpr u8 kNewFrame     = 2;
inline constexpr u8 kBothFrames   = kClassicFrame | kNewFrame;

struct PanelSpec {
    const char*      id{};       // stable window identity and its key in echo_editor_layout.ini; never rename
    const char*      title{};    // tab text, after the icon
    const char*      icon{};     // ICON_LC_*
    DockSlot         slot{DockSlot::Centre};
    int              order{};    // tab order within the slot
    void           (*body)(Shell&){};
    ImGuiWindowFlags flags{};
    bool             edge_to_edge{};   // no window padding (the viewport image)
    bool             starts_closed{};  // not shown by the default layout; the View menu or show_panel opens it
    ModeMask         modes{kAllModes};  // the modes whose panel set holds it (ui_mode.hpp)
    ModeMask         focus_in{};        // the modes that bring its tab forward on entry
    u8               frames{kBothFrames};
    const char*      alias_of{};        // set: no window of its own; showing it shows that panel at alias_tab
    int              alias_tab{};
    bool           (*shown_when)(const Shell&){};   // set: the open panel draws only while it returns true
};

// The shell owns each panel's window, dock placement, open flag and View menu entry, and calls
// `body` between Begin and End only while the window is visible. A panel lives in its own .cpp
// under src/shell-ui/app/ and registers itself there:
//
//     const PanelRegistration kMyPanel{{.id = "MyPanel", .title = "My Panel", .icon = ICON_LC_BOX,
//                                       .slot = DockSlot::Right, .order = 5, .body = draw_my_panel}};
//
// Every app/*.cpp is linked straight into echo_editor, so the registration always runs.
void register_panel(const PanelSpec&);
// Opens the panel registered as `id` and brings its tab forward.
void show_panel(std::string_view id);
bool panel_is_open(std::string_view id);
// The title panel `id` registered: what its tab and the View menu show.
std::string_view panel_title(std::string_view id);
// Opens or closes the panel registered as `id` without bringing it forward.
void set_panel_open(std::string_view id, bool open);
// Every registered panel, in dock slot then tab order.
std::vector<const PanelSpec*> registered_panels();
// The tab an alias asked `id` to show since the last call, else -1.
int take_alias_tab(std::string_view id);

struct PanelRegistration {
    explicit PanelRegistration(const PanelSpec& spec) { register_panel(spec); }
};

inline float px(float units) { return std::round(units * ui_scale()); }

// dock_layout.cpp: the toolbar's icon-and-label button (its tooltip is ui_text `key`) and divider.
enum class ButtonKind : u8 { Plain, Toggled, Primary };
bool toolbar_button(const char* icon, const char* label, const char* key, ButtonKind kind = ButtonKind::Plain,
                    bool enabled = true);
void toolbar_divider();

// rules_sections.cpp: the open level's gameplay pieces, re-read after each edit, and the game
// mode Play and Export use (the one chosen in Level & Rules, else inferred from the pieces).
const model::gameplay::Gameplay& gameplay_pieces(Shell&);
const model::gameplay::Preset&   rules_preset(Shell&);
std::string                      rules_gametype(Shell&);   // the -gametype Play and the map file use

// Where a Hierarchy row's name must end and its grey kind text starts, in screen x. The kind sits
// right-aligned before the row's icons and the name is cut with an ellipsis before it; a row too
// narrow to give the name at least the kind's width drops the kind (the tooltip still names it).
struct RowTextLayout {
    float name_right_limit{};
    float kind_left{};
    bool  kind_shown{};
    bool  name_cut{};
};

inline RowTextLayout row_text_layout(float label_left, float icons_left, float name_width, float kind_width, float gap) {
    RowTextLayout out;
    out.kind_left = icons_left - gap - kind_width;
    out.kind_shown = kind_width > 0.f && out.kind_left - gap - label_left >= kind_width;
    out.name_right_limit = out.kind_shown ? out.kind_left - gap : icons_left - gap;
    out.name_cut = label_left + name_width > out.name_right_limit;
    return out;
}

// event_xref_hookup.cpp: rebuilds the editor's EventRegistry when the document or the map changed since the last call.
void refresh_event_registry(Shell&);
// F5's must-fail: key the registry on the Document's map name (empty on a fresh stock level), as it once did.
void set_event_registry_document_map_mutant(bool on);
// The Hierarchy filter's "Show every type" and "Show none" button centres as last drawn (for selftests).
struct HierarchyShowButtons {
    ImVec2 every;
    ImVec2 none;
};
// The level look's fog density slider (one undo entry per change), or why the level has none.
void draw_fog_density(Shell&);
// vis_zones_panel.cpp: the Inspector's visibility rule for the object and, when it is selected, the whole selection.
void draw_visibility_rule_section(Shell&, const model::Actor&, bool locked);
// Where a card's or the Events panel's go-to lands: select an object, open a script's graph, or pick an event.
void follow_navigation(Shell&, const ui::inspect::NavTarget&);
// The Content shelf's kit `key` placed at `point` as the shelf places it (requires offered). While the shelf reads,
// the kit waits and tick_content places it once the shelf is ready. False when the shelf has no such kit.
bool place_kit_by_key(Shell&, std::string_view key, Vec3 point);
void tick_content(Shell&);   // every frame: finishes the kit shelf a queued kit waits on, then places it

}  // namespace echo::shell

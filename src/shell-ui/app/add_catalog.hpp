#pragma once
#include <algorithm>
#include <cstddef>
#include <functional>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/foundation/primitives.hpp>
#include <lucide_icons.h>

namespace echo::persist { struct LibraryKiosk; }

namespace echo::shell {

struct Shell;

// Every thing the editor can add, in one table that the Add popover, the "Add" menus and the command search all
// present. Each row's run_add calls what the older menu item for it calls, so those items stay as aliases.
enum class AddItem : u8 {
    Props, Kits, Effects,
    PointLight, SpotLight, SunLight,
    SpawnBlue, SpawnOrange, SpawnSpectators, SpawnSocial, TriggerVolume, Teleport,
    CapturePoint, PayloadCart, TrackPoint, Button, StockKiosk, SetUpGameMode,
    NewScreen,
    AmbientSound, SoundPoint, ReverbZone,
    SmoothingBox, SmoothingPanel,
    CullingZone,
    ReflectionProbe,
    ObjectTemplate,
    LightStrip, ScreenStrip,
    Goal, KillVolume, Checkpoint, Decal, LaunchTubes,
    LaunchTubeSingle,
    SlidingDoor,
    Count
};

// Direct runs at once; Submenu lists choices (stock kiosks, ambient sounds, templates); Library opens that tab.
enum class AddKind : u8 { Direct, Submenu, Library };

struct AddEntry {
    AddItem     id{};
    const char* label{};
    const char* icon{};
    const char* category{};
    const char* parity_path{};   // gui_parity.hpp's path: where the assistant does the same thing
    AddKind     kind{};
};

inline constexpr AddEntry kAddCatalog[] = {
    {AddItem::Props, "Props", ICON_LC_PACKAGE, "Props, Kits, Effects", "view:library tab", AddKind::Library},
    {AddItem::Kits, "Kits", ICON_LC_LAYERS, "Props, Kits, Effects", "view:library tab", AddKind::Library},
    {AddItem::Effects, "Effects", ICON_LC_SPARKLES, "Props, Kits, Effects", "view:library tab", AddKind::Library},
    {AddItem::PointLight, "Point light", ICON_LC_LIGHTBULB, "Lights", "op:create", AddKind::Direct},
    {AddItem::SpotLight, "Spot light", ICON_LC_FLASHLIGHT, "Lights", "op:create", AddKind::Direct},
    {AddItem::SunLight, "Sun (directional light)", ICON_LC_SUN, "Lights", "op:create", AddKind::Direct},
    {AddItem::SpawnBlue, "Blue team spawn point", ICON_LC_MAP_PIN, "Gameplay", "op:create", AddKind::Direct},
    {AddItem::SpawnOrange, "Orange team spawn point", ICON_LC_MAP_PIN, "Gameplay", "op:create", AddKind::Direct},
    {AddItem::SpawnSpectators, "Spectator spawn point", ICON_LC_MAP_PIN, "Gameplay", "op:create", AddKind::Direct},
    {AddItem::SpawnSocial, "Social (lobby) spawn point", ICON_LC_MAP_PIN, "Gameplay", "op:create", AddKind::Direct},
    {AddItem::TriggerVolume, "Trigger zone", ICON_LC_BOX, "Gameplay", "op:create", AddKind::Direct},
    {AddItem::Teleport, "Teleport", ICON_LC_MAP_PIN, "Gameplay", "op:create", AddKind::Direct},
    {AddItem::CapturePoint, "Capture point", ICON_LC_FLAG, "Gameplay", "op:create", AddKind::Direct},
    {AddItem::PayloadCart, "Payload cart and track", ICON_LC_ROUTE, "Gameplay", "op:create", AddKind::Direct},
    {AddItem::TrackPoint, "Track point", ICON_LC_GIT_COMMIT_HORIZONTAL, "Gameplay", "op:track.insert", AddKind::Direct},
    {AddItem::Button, "Button", ICON_LC_MOUSE_POINTER_CLICK, "Gameplay", "op:create", AddKind::Direct},
    {AddItem::StockKiosk, "Stock kiosk", ICON_LC_MONITOR, "Gameplay", "op:create", AddKind::Submenu},
    {AddItem::SetUpGameMode, "Set up the game mode...", ICON_LC_TROPHY, "Gameplay", "view:workspace mode", AddKind::Direct},
    {AddItem::NewScreen, "New screen", ICON_LC_MONITOR, "Screens", "op:screen.new", AddKind::Direct},
    {AddItem::AmbientSound, "Ambient sound", ICON_LC_AUDIO_LINES, "Audio", "op:create", AddKind::Submenu},
    {AddItem::SoundPoint, "Sound point (for scripts)", ICON_LC_SPEAKER, "Audio", "op:create", AddKind::Direct},
    {AddItem::ReverbZone, "Echo area", ICON_LC_WAVES, "Audio", "op:create", AddKind::Direct},
    {AddItem::SmoothingBox, "Smoothing box", ICON_LC_BOX, "Collision", "op:smoothing.add", AddKind::Direct},
    {AddItem::SmoothingPanel, "Smoothing panel", ICON_LC_SQUARE, "Collision", "op:smoothing.add", AddKind::Direct},
    {AddItem::CullingZone, "Visibility zone", ICON_LC_SCAN_EYE, "Visibility zone", "op:zone.add", AddKind::Direct},
    {AddItem::ReflectionProbe, "Reflection point", ICON_LC_APERTURE, "Reflection point", "op:probe.add", AddKind::Direct},
    {AddItem::ObjectTemplate, "Object template", ICON_LC_LAYOUT_TEMPLATE, "Templates", "op:create", AddKind::Submenu},
    {AddItem::LightStrip, "Light strip", ICON_LC_LIGHTBULB, "Content strips", "op:create", AddKind::Direct},
    {AddItem::ScreenStrip, "Screen strip", ICON_LC_MONITOR, "Content strips", "op:create", AddKind::Direct},
    {AddItem::Goal, "Goal", ICON_LC_GOAL, "Gameplay", "op:create", AddKind::Direct},
    {AddItem::KillVolume, "Kill zone", ICON_LC_SKULL, "Gameplay", "op:create", AddKind::Direct},
    {AddItem::Checkpoint, "Checkpoint", ICON_LC_FLAG_TRIANGLE_RIGHT, "Gameplay", "op:create", AddKind::Direct},
    {AddItem::Decal, "Decal", ICON_LC_STAMP, "Props, Kits, Effects", "op:create", AddKind::Direct},
    {AddItem::LaunchTubes, "Launch tubes (the arena's ten)", ICON_LC_ROCKET, "Gameplay", "op:create", AddKind::Direct},
    {AddItem::LaunchTubeSingle, "Launch tube (one)", ICON_LC_ROCKET, "Gameplay", "op:create", AddKind::Direct},
    {AddItem::SlidingDoor, "Sliding door", ICON_LC_DOOR_OPEN, "Gameplay", "op:create", AddKind::Direct},
};
static_assert(std::size(kAddCatalog) == static_cast<std::size_t>(AddItem::Count));

constexpr bool add_catalog_in_enum_order() {
    for (std::size_t i = 0; i < std::size(kAddCatalog); ++i) {
        if (kAddCatalog[i].id != static_cast<AddItem>(i)) return false;
    }
    return true;
}
static_assert(add_catalog_in_enum_order(), "kAddCatalog is indexed by AddItem");

constexpr const AddEntry& add_entry(AddItem item) { return kAddCatalog[static_cast<std::size_t>(item)]; }

// The stock component naming the object kind a row places from the stock census's templates (object_templates.hpp),
// so its components and field values are a stock object's; nullptr for the other rows.
constexpr const char* add_template_type(AddItem item) {
    switch (item) {
        case AddItem::Goal:       return "CR15FlagBaseCRWin10";
        case AddItem::KillVolume: return "CR15KillVolCRWin10";
        case AddItem::Checkpoint: return "CCheckpointCRWin10";
        case AddItem::Decal:      return "CDecalCRWin10";
        default:                  return nullptr;
    }
}

// For must-fail mutants only (add_catalog_tests). SourcelessRow: the one-tube row names no kit. VaryEveryRow: every
// row varies as a prop does.
enum class AddRowMutant : u8 { None, SourcelessRow, VaryEveryRow };
inline AddRowMutant& add_row_mutant() {
    static AddRowMutant mutant = AddRowMutant::None;
    return mutant;
}

// The data/kits/<key>.tsv a row places, whose `source` names the stock level its members come from; nullptr for
// the other rows. The one tube is a stock tube's members, grouped by tools/stock_volume_events.py.
inline const char* add_kit_key(AddItem item) {
    switch (item) {
        case AddItem::CapturePoint:     return "combat_capture_point";
        case AddItem::PayloadCart:      return "combat_payload";
        case AddItem::LaunchTubes:      return "arena_tubes";
        case AddItem::LaunchTubeSingle: return add_row_mutant() == AddRowMutant::SourcelessRow ? nullptr : "arena_tubes_single";
        default:                        return nullptr;
    }
}

// The row a placement's Placement options variation is drawn for (placement_vary.hpp): the row itself, so only the
// prop rows turn and size, and spawns, goals, volumes and kits place exactly as asked.
inline AddItem add_variation_row(AddItem item) {
    return add_row_mutant() == AddRowMutant::VaryEveryRow ? AddItem::Props : item;
}

// Where the thing lands: the clicked point of a context menu, else where the old menu item puts it.
struct AddPlace {
    std::optional<Vec3> at;
    std::optional<Vec3> normal;   // the surface's at `at`, facing the camera: a decal lies on it
};

bool run_add(Shell&, AddItem, const AddPlace& = {});   // false: nothing was added
void open_add_popup(Shell&, const AddPlace&);
// Interface addition (FW-VOLUMES, real-click selftests): Add menu items note their screen centre when drawn, under
// "add" (the menu), a category name, a registered row's key, or "volume:<kind>"; nullopt unless drawn in the last 2 frames.
void note_add_menu_item(std::string_view key);
void draw_add_popup(Shell&);
void draw_add_menu(Shell&, const AddPlace&);   // the "Add" submenu: the catalog by category

// Rows a packet adds from its own file (FW 2.0 item 1): the menu, the popover, its search and the command search draw
// them after the fixed rows of their category, and new categories after the fixed ones.
struct AddRow {
    std::string_view key;          // stable, [a-z0-9_.]+, e.g. "volume", "blockout"; palette id "add.<key>"
    std::string_view label;        // literal (ui_inventory scans it), real words
    std::string_view icon;         // ICON_LC_*
    std::string_view category;     // an existing kAddCatalog category, or a new literal one
    std::string_view parity_path;  // gui_parity path ("op:create", "kind:..."); "gap:" is refused at start-up
    AddKind          kind{AddKind::Direct};
    bool        (*run)(Shell&, const AddPlace&) = nullptr;                 // Direct: false = nothing added, reason logged
    void        (*submenu)(Shell&, const AddPlace&) = nullptr;             // Submenu: draws its MenuItems
    const char* (*unavailable)(Shell&) = nullptr;                          // null or "" = enabled, else greyed + tooltip
    int          order = 100;                                              // within its category, after the fixed rows
};
struct AddRowRegistration { explicit AddRowRegistration(const AddRow&); };
std::span<const AddRow>  registered_add_rows();    // sorted by (category, order, key)
std::vector<std::string> add_row_errors();          // duplicate key, null run for Direct, null submenu for Submenu, gap: parity

// Inline, so the agent's parity check (echo_agent, no app sources) reads the same registry the editor fills.
namespace add_rows_detail {
struct Store {
    std::vector<AddRow>      registered;   // in registration order
    std::vector<AddRow>      rows;         // the ones add_row_errors() does not refuse, sorted
    std::vector<std::string> labels;       // rows[i].label, NUL-terminated
    std::vector<std::string> menu_labels;  // "<icon>  <label>"
    std::vector<std::string> categories;   // rows[i].category, NUL-terminated
    std::vector<std::string> new_categories;   // categories no kAddCatalog row has, in row order
    bool                     stale{true};
};
inline Store& store() {
    static Store s;
    return s;
}
// Must-fail mutants of fw_seam_tests --row add (6.3): seam-duplicate-accepted, seam-gap-accepted.
enum class Mutant : u8 { None, DuplicateAccepted, GapAccepted };
inline Mutant& mutant() {
    static Mutant m{Mutant::None};
    return m;
}
inline void set_mutant(Mutant m) {
    mutant() = m;
    store().stale = true;
}
inline bool valid_key(std::string_view key) {
    if (key.empty()) return false;
    for (const char c : key)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.')) return false;
    return true;
}
// Why `row` is refused, given the keys accepted before it; empty when it is drawn.
inline std::string problem(const AddRow& row, std::span<const AddRow> earlier) {
    const std::string id = "add." + std::string(row.key);
    if (!valid_key(row.key)) return id + ": the key is not [a-z0-9_.]+";
    if (mutant() != Mutant::DuplicateAccepted)
        for (const AddRow& e : earlier)
            if (e.key == row.key) return id + ": the key is registered twice";
    if (row.label.empty()) return id + ": the row has no label";
    if (row.category.empty()) return id + ": the row has no category";
    if (row.kind == AddKind::Submenu ? row.submenu == nullptr : row.run == nullptr)
        return id + (row.kind == AddKind::Submenu ? ": a Submenu row has no submenu" : ": a Direct row has no run");
    if (row.parity_path.empty() || (row.parity_path.starts_with("gap:") && mutant() != Mutant::GapAccepted))
        return id + ": parity path '" + std::string(row.parity_path) + "' is a gap; name what the assistant does instead";
    return {};
}
inline void refresh() {
    Store& s = store();
    if (!s.stale) return;
    s.stale = false;
    s.rows.clear();
    for (std::size_t i = 0; i < s.registered.size(); ++i)
        if (problem(s.registered[i], std::span<const AddRow>(s.registered.data(), i)).empty()) s.rows.push_back(s.registered[i]);
    std::ranges::sort(s.rows, [](const AddRow& a, const AddRow& b) {
        if (a.category != b.category) return a.category < b.category;
        if (a.order != b.order) return a.order < b.order;
        return a.key < b.key;
    });
    s.labels.clear();
    s.menu_labels.clear();
    s.categories.clear();
    s.new_categories.clear();
    for (const AddRow& r : s.rows) {
        s.labels.emplace_back(r.label);
        s.menu_labels.push_back(std::string(r.icon) + "  " + std::string(r.label));
        s.categories.emplace_back(r.category);
        const bool fixed = std::ranges::any_of(kAddCatalog, [&](const AddEntry& e) { return r.category == e.category; });
        if (!fixed && (s.new_categories.empty() || s.new_categories.back() != r.category)) s.new_categories.emplace_back(r.category);
    }
}
inline std::size_t index_of(const AddRow& row) {
    return static_cast<std::size_t>(&row - store().rows.data());
}
}  // namespace add_rows_detail

inline AddRowRegistration::AddRowRegistration(const AddRow& row) {
    add_rows_detail::Store& s = add_rows_detail::store();
    s.registered.push_back(row);
    s.stale = true;
}
inline std::span<const AddRow> registered_add_rows() {
    add_rows_detail::refresh();
    return add_rows_detail::store().rows;
}
inline std::vector<std::string> add_row_errors() {
    const std::vector<AddRow>& all = add_rows_detail::store().registered;
    std::vector<std::string>   out;
    for (std::size_t i = 0; i < all.size(); ++i) {
        std::string why = add_rows_detail::problem(all[i], std::span<const AddRow>(all.data(), i));
        if (!why.empty()) out.push_back(std::move(why));
    }
    return out;
}
// The rows of one category (contiguous: the rows are sorted by category).
inline std::span<const AddRow> registered_add_rows_in(std::string_view category) {
    const std::span<const AddRow> rows = registered_add_rows();
    const auto [first, last] = std::ranges::equal_range(rows, category, std::less<>{}, &AddRow::category);
    return {first, last};
}
// Categories only registered rows have, after the fixed ones.
inline std::span<const std::string> registered_add_categories() {
    add_rows_detail::refresh();
    return add_rows_detail::store().new_categories;
}
// The row's texts as C strings, built once (rows are literals, but a string_view promises no NUL).
inline const char* add_row_label(const AddRow& row) { return add_rows_detail::store().labels[add_rows_detail::index_of(row)].c_str(); }
inline const char* add_row_menu_label(const AddRow& row) { return add_rows_detail::store().menu_labels[add_rows_detail::index_of(row)].c_str(); }
inline const char* add_row_category(const AddRow& row) { return add_rows_detail::store().categories[add_rows_detail::index_of(row)].c_str(); }

// The kiosks and kiosk pictures the Library, the menus and Details name. Read once for each game install.
const std::vector<persist::LibraryKiosk>& library_kiosks(Shell&);
const persist::LibraryKiosk*              draw_kiosk_items(Shell&);   // as menu items; the one clicked, or nullptr

// Registered rows in the editor (add_catalog.cpp, add_popup.cpp).
const char* registered_add_disabled_reason(Shell&, const AddRow&);   // null while the row can run
bool        draw_registered_add_row(Shell&, const AddRow&, const AddPlace&);   // true when a Direct row ran
bool        run_registered_add(Shell&, const AddRow&, const AddPlace& = {});   // a Submenu row opens the popover there
void        set_add_category_name(std::string_view category);                   // the popover shows that category

}  // namespace echo::shell

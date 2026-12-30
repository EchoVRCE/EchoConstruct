// Screen UI cards for the types the EDITORUX18 census left without one: shared screens, pages, the pointer interface
// and the settings components. The values the game reads as references to other actors or components are editable;
// the page tables are wired to their canvas, so their rows show read-only and their count never changes here.
#include "media_editors.hpp"
#include "editor_kit.hpp"
#include <ui/inspect.hpp>
#include <ui/inspect_setup.hpp>
#include <ui/names.hpp>
#include <ui/screen_kinds.hpp>
#include <ui/stock_lift_service.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/spec-registry/registry.hpp>
#include <imgui.h>
#include <algorithm>
#include <array>
#include <cinttypes>
#include <span>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>
#include "../kit_imgui.hpp"

namespace echo::ui::inspect {
using namespace editor_kit;

// The badge is the same for every card of a screen actor, so only the first screen card shows it. Refreshed when a
// lift finishes, the document is edited or the selection moves, so the card does not copy the lift table every frame.
void screen_script_header(EditContext& edit) {
    const std::vector<model::ComponentInstance>& components = edit.actor().components;
    const auto first_screen_card = std::find_if(components.begin(), components.end(), [](const model::ComponentInstance& c) {
        const ComponentEditor* card = editor_for(c.system);
        return card != nullptr && card->header == &screen_script_header;
    });
    if (first_screen_card - components.begin() != edit.component_index()) return;
    struct Cache {
        const model::Document*    doc{};
        ActorId                   actor{};
        u64                       revision{~u64{0}};
        u64                       lifts{~u64{0}};
        std::vector<ScreenScript> scripts;
    };
    static Cache cache;
    const u64    revision = edit.controller().edit_revision();
    const u64    lifts = stock_lift_generation();
    if (cache.doc != &edit.document() || !(cache.actor == edit.actor().id) || cache.revision != revision || cache.lifts != lifts) {
        cache = {&edit.document(), edit.actor().id, revision, lifts, screen_scripts_of(edit.actor(), stock_lift_results())};
        for (const ScreenScript& script : cache.scripts) {
            if (script.pending) request_stock_lift(script.asset);
        }
    }
    const auto blocked = std::find_if(cache.scripts.begin(), cache.scripts.end(),
                                      [](const ScreenScript& s) { return !s.editable && !s.pending; });
    if (blocked == cache.scripts.end()) return;
    ::echo::shell::kit::TextColored(to_vec4(tok::warn), "Script not editable yet");
    if (ImGui::IsItemHovered()) {
        ::echo::shell::kit::SetTooltip(::echo::shell::kit::format("This screen runs %s: %s. It still runs in game, unchanged; its logic becomes editable once that "
                          "script's lift is verified. Library > Scripts shows its state.",
                          display_symbol(edit.names(), blocked->asset).c_str(), blocked->why.c_str()));
    }
}

namespace {

template <const std::string_view* Fields, std::size_t N>
void level_symbols(const Scope& scope, u32, std::vector<SymbolItem>& out) {
    media::level_values(scope.document(), scope.names(), std::span<const std::string_view>(Fields, N), out);
}

constexpr std::string_view shared_model_fields[] = {"model"};
constexpr std::string_view shared_texture_fields[] = {"texture"};
constexpr std::string_view shared_canvas_fields[] = {"canvasui"};
constexpr std::string_view exclusive_group_fields[] = {"exclusivegroup"};
constexpr std::string_view target_page_fields[] = {"subsystemtargetpage.name"};
constexpr SymbolSource shared_models = level_symbols<shared_model_fields, std::size(shared_model_fields)>;
constexpr SymbolSource shared_textures = level_symbols<shared_texture_fields, std::size(shared_texture_fields)>;
constexpr SymbolSource shared_canvases = level_symbols<shared_canvas_fields, std::size(shared_canvas_fields)>;
constexpr SymbolSource exclusive_groups = level_symbols<exclusive_group_fields, std::size(exclusive_group_fields)>;
constexpr SymbolSource target_pages = level_symbols<target_page_fields, std::size(target_page_fields)>;

constexpr std::string_view kPad28[] = {"props_pad28"};

// Read-only rows: max 1 hides Add and Duplicate once a row exists, and no row count reaches the minimum, so none
// can be removed. An empty table offers a disabled Add.
constexpr u32 kKeepAllRows = ~0u;

void print_symbol(const EditContext& edit, std::string_view label, const model::FieldValue* v) {
    const Symbol64* symbol = v != nullptr ? std::get_if<Symbol64>(&v->v) : nullptr;
    const u64       hash = symbol != nullptr ? static_cast<u64>(*symbol) : 0;
    const std::string_view name = hash != 0 ? edit.names().lookup(hash) : std::string_view{};
    if (hash == 0) ::echo::shell::kit::Text(::echo::shell::kit::format("%.*s: (none)", static_cast<int>(label.size()), label.data()));
    else if (!name.empty()) ::echo::shell::kit::Text(::echo::shell::kit::format("%.*s: %.*s", static_cast<int>(label.size()), label.data(), static_cast<int>(name.size()), name.data()));
    else ::echo::shell::kit::Text(::echo::shell::kit::format("%.*s: %s", static_cast<int>(label.size()), label.data(), display_symbol(edit.names(), hash).c_str()));
}

// ── Shared screen (CSharedCanvasUICR): this actor's model shows another actor's canvas (arena score panels).

bool is_canvas_host(const model::ComponentInstance& component) {
    static const registry::CrLayout* layout = registry::cr_layout_for_type(registry::type_key_of_name("CCanvasUICRWin10"));
    return layout != nullptr && component.system == registry::system_key_of(*layout);
}
void canvas_hosts(const Scope& scope, u32, std::vector<SymbolItem>& out) {
    out.clear();
    for (const model::Actor& actor : scope.document().actors) {
        if (std::ranges::any_of(actor.components, is_canvas_host)) out.push_back({static_cast<u64>(actor.nodeid), actor_label(scope, actor), {}});
    }
}

constexpr FieldSpec kSharedCanvasFields[] = {
    {.field = "canvasuiactor.nodeid", .label = "Screen object",
     .tooltip = "The object whose screen this object shows. It must carry the screen named below.",
     .widget = Widget::ActorRef, .source = canvas_hosts},
    {.field = "canvasui", .label = "Screen to show",
     .tooltip = "The screen component, on the screen object, whose picture is shown. Offers the names the level's shared "
                "screens already use.",
     .widget = Widget::Symbol, .source = shared_canvases},
    {.field = "model", .label = "Model",
     .tooltip = "The model component on this object that the picture is drawn on.", .widget = Widget::Symbol,
     .source = shared_models},
    {.field = "texture", .label = "Replaced texture",
     .tooltip = "The texture of the model the picture replaces. None: the screen's own texture.",
     .widget = Widget::Symbol, .source = shared_textures},
};
constexpr std::string_view kSharedCanvasHidden[] = {"props_pad28", "canvasuiactor.type", "canvasuiactor.pad12"};

// ── Pages (CR15UIPageCR, CR15UIPage2CR)

#define ECHO_CONNECTION_COLUMNS(what)                                                                        \
    {.field = "name", .label = "Actor", .tooltip = "The " what " object (name, as stored).", .widget = Widget::ActorRef, \
     .read_only = true}

constexpr FieldSpec kPageActorColumns[] = {ECHO_CONNECTION_COLUMNS("page's")};
constexpr FieldSpec kLayoutColumns[] = {ECHO_CONNECTION_COLUMNS("layout")};
constexpr FieldSpec kExclusivePageColumns[] = {ECHO_CONNECTION_COLUMNS("exclusive page's")};
constexpr FieldSpec kExternalPageColumns[] = {ECHO_CONNECTION_COLUMNS("external target page's")};
#undef ECHO_CONNECTION_COLUMNS

constexpr FieldSpec kCanvasItemColumns[] = {
    {.field = "SCanvasItemConnection_0", .label = "Word 1", .tooltip = "SCanvasItemConnection_0, as stored.",
     .widget = Widget::Int64, .read_only = true},
    {.field = "SCanvasItemConnection_8", .label = "Word 2", .tooltip = "SCanvasItemConnection_8, as stored.",
     .widget = Widget::Int64, .read_only = true},
    {.field = "SCanvasItemConnection_16", .label = "Word 3", .tooltip = "SCanvasItemConnection_16, as stored.",
     .widget = Widget::Int64, .read_only = true},
    {.field = "SCanvasItemConnection_24", .label = "Word 4", .tooltip = "SCanvasItemConnection_24, as stored.",
     .widget = Widget::Int64, .read_only = true},
};
constexpr FieldSpec kElementColumns[] = {
    {.field = "widget.name", .label = "Widget", .tooltip = "The screen widget this page sets (widget.name).",
     .widget = Widget::Symbol, .read_only = true},
    {.field = "state", .label = "State", .tooltip = "The state the widget takes while the page shows (state).",
     .widget = Widget::Symbol, .read_only = true},
};

#define ECHO_FIXED_LIST(t, l, i, c) \
    {.table = t, .label = l, .item_label = i, .columns = c, .min_rows = kKeepAllRows, .max_rows = 1}

constexpr ListSpec kPageLists[] = {
    ECHO_FIXED_LIST("actors", "Actors", "Actor", kPageActorColumns),
    ECHO_FIXED_LIST("layouts", "Layouts", "Layout", kLayoutColumns),
    ECHO_FIXED_LIST("exclusivepages", "Exclusive pages", "Page", kExclusivePageColumns),
    ECHO_FIXED_LIST("canvasitems", "Screen items", "Item", kCanvasItemColumns),
};
constexpr ListSpec kPage2Lists[] = {
    ECHO_FIXED_LIST("elements", "Elements", "Element", kElementColumns),
    ECHO_FIXED_LIST("actors", "Actors", "Actor", kPageActorColumns),
    ECHO_FIXED_LIST("layouts", "Layouts", "Layout", kLayoutColumns),
    ECHO_FIXED_LIST("exclusivepages", "Exclusive pages", "Page", kExclusivePageColumns),
    ECHO_FIXED_LIST("externaltargetpages", "External target pages", "Page", kExternalPageColumns),
};

constexpr FieldSpec kPageFields[] = {
    {.field = "exclusivegroup", .label = "Exclusive group",
     .tooltip = "Pages in the same group replace each other: showing one hides the rest. Offers the groups the level's "
                "pages already use.",
     .widget = Widget::Symbol, .source = exclusive_groups},
};
constexpr FieldSpec kPage2Fields[] = {
    {.field = "subsystemtargetpage.name", .label = "Target page",
     .tooltip = "The page the UI system opens through this page. Offers the target pages the level's pages already use.",
     .widget = Widget::Symbol, .source = target_pages},
};
constexpr std::string_view kPage2Hidden[] = {"props_pad28", "subsystemtargetpage.type", "subsystemtargetpage.pad12"};

void page_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("A screen page: the widgets, layouts and objects it shows. The Screen page edits the page's text and "
                       "pictures; the rows below are wired to the screen and show as stored.");
}

// ── Settings (CR15UISettingsCR, CR15NetUISettingsCR, CSettingsUICR, CSettingsTranslatorCR)

// `filename` is a char table; the name is read into a fixed buffer, so drawing allocates nothing.
void settings_file_body(EditContext& edit) {
    char      text[128];
    const u32 rows = std::min<u32>(edit.row_count("filename"), sizeof text - 1);
    u32       length = 0;
    for (; length < rows; ++length) {
        const model::FieldValue* v = edit.value(RowRef{"filename", length}, "c");
        const u32*               c = v != nullptr ? std::get_if<u32>(&v->v) : nullptr;
        if (c == nullptr || *c == 0) break;
        text[length] = static_cast<char>(*c);
    }
    text[length] = '\0';
    ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("Settings file (filename): %s", length == 0 ? "(none)" : text));
    ::echo::shell::kit::TextDisabled("The engine reads the UI settings from this file; the name shows as stored.");
}

constexpr FieldSpec kSettingsExclusionColumns[] = {
    {.field = "value", .label = "Setting", .tooltip = "A setting this screen leaves out (exclusionset).",
     .widget = Widget::Symbol, .read_only = true},
};
constexpr ListSpec kSettingsUiLists[] = {
    ECHO_FIXED_LIST("exclusionset", "Left-out settings", "Setting", kSettingsExclusionColumns),
};
#undef ECHO_FIXED_LIST
constexpr FieldSpec kSettingsUiFields[] = {
    {.field = "settingsdata.lo", .label = "Settings data (low word)",
     .tooltip = "settingsdata.lo: the low 64 bits of the settings reference, as stored.", .widget = Widget::Int64,
     .read_only = true},
    {.field = "settingsdata.hi", .label = "Settings data (high word)",
     .tooltip = "settingsdata.hi: the high 64 bits of the settings reference, as stored.", .widget = Widget::Int64,
     .read_only = true},
};
void settings_ui_body(EditContext& edit) {
    print_symbol(edit, "Component", edit.value("name"));
    ::echo::shell::kit::TextDisabled("The in-game settings screen. Its settings reference and left-out list show as stored.");
}

void translator_body(EditContext& edit) {
    print_symbol(edit, "Component", edit.value("name"));
    ::echo::shell::kit::TextWrapped("Turns the player's settings into the values the game reads. It holds no values of its own.");
}
void pointer_body(EditContext&) {
    ::echo::shell::kit::TextWrapped("Lets the player's pointer press this object's screen. The game fails the level when a screen's object "
                       "has none. It holds no values of its own.");
}

constexpr FieldSpec kPointerMeshFields[] = {
    {.field = "width", .label = "Width", .tooltip = "How wide the screen is.", .widget = Widget::Float, .min = 0.01f, .max = 100.f, .speed = 0.01f, .unit = "m"},
    {.field = "height", .label = "Height", .tooltip = "How high the screen is.", .widget = Widget::Float, .min = 0.01f, .max = 100.f, .speed = 0.01f, .unit = "m"},
    {.field = "angle", .label = "Curve", .tooltip = "How far the screen bends around the player. The game's own screens use 1 to 40 degrees.",
     .widget = Widget::Float, .min = 0.f, .max = 180.f, .speed = 0.5f},
};
constexpr std::string_view kPointerMeshHidden[] = {"props_pad28", "word48", "pad60", "symbol64"};

const ComponentEditor kEditors[] = {
    {.type_name = "CR15PointerMeshCR", .title = "Screen surface", .fields = kPointerMeshFields, .hidden = kPointerMeshHidden, .order = 229, .header = screen_script_header},
    {.type_name = "CSharedCanvasUICR", .title = "Shared screen", .fields = kSharedCanvasFields, .hidden = kSharedCanvasHidden,
     .order = 230, .header = screen_script_header},
    {.type_name = "CR15UIPageCR", .title = "Screen page", .fields = kPageFields, .lists = kPageLists, .hidden = kPad28,
     .draw = page_body, .order = 231, .header = screen_script_header},
    {.type_name = "CR15UIPage2CR", .title = "Screen page", .fields = kPage2Fields, .lists = kPage2Lists, .hidden = kPage2Hidden,
     .draw = page_body, .order = 232, .header = screen_script_header},
    {.type_name = "CR15PointerInterfaceCR", .title = "Pointer interface", .hidden = kPad28, .draw = pointer_body, .order = 233, .header = screen_script_header},
    {.type_name = "CR15UISettingsCR", .title = "UI settings", .hidden = kPad28, .draw = settings_file_body, .order = 234, .header = screen_script_header},
    {.type_name = "CR15NetUISettingsCR", .title = "Network UI settings", .hidden = kPad28, .draw = settings_file_body, .order = 235, .header = screen_script_header},
    {.type_name = "CSettingsUICR", .title = "Settings screen", .fields = kSettingsUiFields, .lists = kSettingsUiLists,
     .hidden = kPad28, .draw = settings_ui_body, .order = 236, .header = screen_script_header},
    {.type_name = "CSettingsTranslatorCR", .title = "Settings translator", .hidden = kPad28, .draw = translator_body, .order = 237, .header = screen_script_header},
};

template <std::size_t... I>
auto register_all(std::index_sequence<I...>) {
    return std::array<ComponentEditorRegistration, sizeof...(I)>{ComponentEditorRegistration{kEditors[I]}...};
}
const auto kRegistrations = register_all(std::make_index_sequence<std::size(kEditors)>{});

}  // namespace

}  // namespace echo::ui::inspect

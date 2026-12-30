// The Materials window: what the selected objects wear, one material with all its settings and layers, and the lists of
// this map's, the game's and the saved materials. Its pages are drawn by the material_*.cpp files.
#include <ui/shell_layout.hpp>

#include <algorithm>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <imgui.h>

#include <lucide_icons.h>

#include <ui/material_api.hpp>

#include "bake_ui.hpp"
#include "kit_imgui.hpp"
#include "material_editor.hpp"
#include "material_editor_view.hpp"
#include "material_surface.hpp"
#include "panels.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "ui_mode.hpp"

namespace echo::shell {
namespace {

constexpr const char* kTool = "materials";
constexpr const char* kObject = "object";
constexpr const char* kSettings = "settings";
constexpr const char* kLayers = "layers";
constexpr const char* kList = "list";

constexpr float kListBeside = 700;    // from this width a list stands beside the other pages, and neither cuts its names
constexpr float kLeastList = 240, kMostList = 320;

enum class List : u8 { Map, Game, Saved };

struct WindowUi {
    std::vector<ActorId> followed;   // the selection the page in front was chosen for
    u64                  map{};
    List                 list{List::Map};
    // Who wears the shown material, read again after an edit or another pick.
    ResourceId           worn_of{};
    u64                  worn_revision{~u64{0}};
    std::vector<ActorId> worn_for;
    std::size_t          wearers{};
    std::size_t          selected_wearers{};
    ResourceId           scrolled_for{};   // another material starts at the top of its page
};

WindowUi& window_ui() {
    static WindowUi w;
    return w;
}

std::vector<ActorId> selected_objects(Shell& s) {
    const std::span<const ActorId> actors = s.controller.selection().actors();
    return {actors.begin(), actors.end()};
}

bool has_model() {
    const MaterialEditorUi& ui = material_editor_state();
    return ui.shown != ResourceId{} && ui.model.graph && ui.model.material == ui.shown;
}

// A material belongs to one map: a resource of the next one may have the same number.
void follow_map(Shell& s) {
    WindowUi& w = window_ui();
    if (std::exchange(w.map, s.controller.document_generation()) == s.controller.document_generation()) return;
    material_editor_state().shown = {};
    w.followed.clear();
    w.worn_revision = ~u64{0};
    w.list = library_rows(s.controller).empty() ? List::Game : List::Map;   // never opens on an empty list
}

void show(Shell& s, ResourceId material, const char* page) {
    follow_map(s);
    material_editor_state().shown = material;
    if (material != ResourceId{}) window_ui().list = List::Map;
    if (!new_layout()) return show_panel("MaterialEditor");
    window_ui().followed = selected_objects(s);
    open_tool(s, kTool, page);
}

// Another pick shows its materials, unless it wears the one that is open: "Select what uses it" stays here.
void follow_selection(Shell& s) {
    WindowUi&            w = window_ui();
    std::vector<ActorId> now = selected_objects(s);
    if (now == w.followed) return;
    w.followed = std::move(now);
    if (w.followed.empty() || (window_page() != kSettings && window_page() != kLayers)) return;
    const std::vector<ActorId> wearers = has_model() ? material_user_actors(s.controller, material_editor_state().model.graph->summary.key) : std::vector<ActorId>{};
    if (std::ranges::none_of(w.followed, [&](ActorId id) { return std::ranges::find(wearers, id) != wearers.end(); })) set_window_page(kObject);
}

// ---- The lists

void draw_list(Shell& s) {
    WindowUi&         w = window_ui();
    MaterialEditorUi& ui = material_editor_state();
    if (kit::BeginSegmented("##lists")) {
        if (kit::SegmentButton("This map", w.list == List::Map)) w.list = List::Map;
        if (kit::SegmentButton("Game", w.list == List::Game)) w.list = List::Game;
        if (kit::SegmentButton("Saved", w.list == List::Saved)) w.list = List::Saved;
        kit::EndSegmented();
    }
    const ResourceId before = ui.shown;
    if (ui.library.import) kit::TextDisabled("Opening a material...");
    if (!ui.refusal.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, to_vec4(tok::warn));
        kit::TextWrapped(kit::format("%s", ui.refusal.c_str()));
        ImGui::PopStyleColor();
    }
    if (w.list == List::Map) {
        if (const std::optional<ResourceId> picked = draw_map_materials(s, ui.shown)) show(s, *picked, window_page() == kLayers ? kLayers : kSettings);
    } else {
        ImGui::BeginChild("rows");
        if (w.list == List::Game) draw_game_materials(s.controller, ui);
        else draw_saved_materials(s.controller, ui);
        ImGui::EndChild();
        if (ui.shown != before) show(s, ui.shown, kSettings);
    }
}

// ---- One material: who a change reaches, then its settings or layers

void count_wearers(Shell& s, const ui::MaterialSummary& shown) {
    WindowUi&                  w = window_ui();
    const std::vector<ActorId> selected = selected_objects(s);
    const bool same_map = w.worn_revision == s.content_revision || s.controller.material_edit_open();   // dragging a value changes no wearer
    if (w.worn_of == shown.id && same_map && w.worn_for == selected) return;
    w.worn_of = shown.id;
    w.worn_revision = s.content_revision;
    w.worn_for = selected;
    const std::vector<ActorId> wearers = material_user_actors(s.controller, shown.key);
    w.wearers = wearers.size();
    w.selected_wearers = static_cast<std::size_t>(std::ranges::count_if(selected, [&](ActorId id) { return std::ranges::find(wearers, id) != wearers.end(); }));
}

// A material's settings belong to the material, so a change here shows on everything that wears it.
void draw_reach(Shell& s, const ui::MaterialSummary& shown) {
    count_wearers(s, shown);
    const std::size_t all = window_ui().wearers;
    const std::size_t wearing = window_ui().selected_wearers;
    if (shown.users == 0) return kit::TextWrapped(kit::text(window_ui().worn_for.empty() ? "Nothing wears it yet. Drag it from the list onto an object, or select one." : "Nothing wears it yet."));
    if (all == 0) return kit::TextWrapped("Applies to: every copy of the imported models that wear it.");
    if (all == 1) return kit::TextWrapped("Applies to: the one object that wears it.");
    kit::TextWrapped(kit::format("Applies to: all %zu objects that wear it.", all));
    if (wearing == 0 || wearing >= all) return;
    if (kit::Button(ICON_LC_COPY "  Only the selected: edit a copy")) {
        ui::MaterialSource from;
        from.custom = shown.id;
        make_own_for_selected(s, from, shown.key, copy_label(s.controller, shown), codecs::EditScope::OnlySelected, window_page() == kLayers);
    }
    if (ImGui::IsItemHovered()) kit::SetTooltip("Gives the selected objects a copy of this material and opens the copy. The others keep this one.");
}

void draw_one(Shell& s, bool layers) {
    MaterialEditorUi& ui = material_editor_state();
    if (ui.shown == ResourceId{}) {
        kit::EmptyState(ICON_LC_PALETTE, "No material is open", "Pick one of your own in the list. To change what an object wears, select it and press Edit or Paint on the page Selected object.");
        if (kit::Button("Selected object")) set_window_page(kObject);
        ImGui::SameLine();
        if (kit::Button("All materials")) set_window_page(kList);
        return;
    }
    if (has_model()) {
        const ui::MaterialSummary shown = ui.model.graph->summary;   // a copy: the button below makes another material the shown one
        kit::PushFont(kit::Font::Heading);
        const std::string name = display_label(s.controller, shown);
        kit::TextUnformatted(ui::shown_text(name.c_str()));
        kit::PopFont();
        draw_reach(s, shown);
        const WindowUi& w = window_ui();
        if (w.selected_wearers < w.worn_for.size() && (shown.users == 0 || w.wearers > 0)) draw_put_on_selected(s, shown);
        ImGui::Spacing();
        if (ui.label.empty() && !ui.label_active) {   // a material of an older map, or an imported one, that nobody named
            ui.label = name;
            if (ui.save_name.empty()) ui.save_name = name;
        }
    }
    ImGui::PushID("one");
    if (layers) draw_paint_layers(s);
    else draw_material_settings(s);
    ImGui::PopID();
}

// ---- The window

// Until Finish lighting the map draws an import by the light at its place, and by a dim plain light where none reaches.
void draw_dark_import_note(Shell& s) {
    const std::span<const ActorId> unlit = unbaked_imports(s);
    if (unlit.empty()) return;
    const auto has_no_light = [&](ActorId id) { return std::ranges::find(unlit, id) != unlit.end(); };
    if (std::ranges::none_of(s.controller.selection().actors(), has_no_light)) return;
    kit::TextWrapped("Lighting isn't finished for this import, so the map can show it darker or flatter than it will be. Its colours are right in the picture on the page Settings; Finish lighting brings them into the map.");
    ImGui::Spacing();
}

// A changed colour can't be told on an object that stands in the dark.
void draw_light_choice(Shell& s) {
    if (s.controller.selection().actors().empty()) return;
    kit::Text("Light on the selected object");
    const bool even = materials_even_light();
    bool       next = even;
    if (kit::BeginSegmented("##material_light")) {
        if (kit::SegmentButton("Even", even)) next = true;
        if (ImGui::IsItemHovered()) kit::SetTooltip("A plain light while you work on its materials, so you can tell its colours even in a dark spot. What glows keeps glowing.");
        if (kit::SegmentButton("As in the map", !even)) next = false;
        if (ImGui::IsItemHovered()) kit::SetTooltip("The light the map gives it at its place, and what glows.");
        kit::EndSegmented();
    }
    if (next != even) {
        set_materials_even_light(next);
        save_settings(s);
        redraw_viewport(s);
    }
    if (next) kit::TextWrapped("In the map it has only the light at its place, so it can look darker once this window is closed.");
    ImGui::Spacing();
}

void draw_page(Shell& s, std::string_view page) {
    use_materials_window();
    kit::ReserveScrollbar();
    if (page == kList) return draw_list(s);
    draw_light_choice(s);
    draw_dark_import_note(s);
    if (page == kSettings || page == kLayers) return draw_one(s, page == kLayers);
    draw_object_materials(s);
}

// In a narrow window the buttons take a second line instead of running out of it.
void draw_pages(std::string_view page, float width) {
    float used = 0;
    bool  open = false;
    const auto button = [&](const char* id, const char* label) {
        const ui::UserText text = ui::shown_text(label);
        const float        needed = kit::SegmentWidth(text) + px(4);
        if (open && used + needed > width) {
            kit::EndSegmented();
            open = false;
        }
        if (!open) {
            open = kit::BeginSegmented(ui::shown_text((std::string("##pages_") + id).c_str()), kit::Size::Md);
            used = 0;
        }
        used += needed;
        if (open && kit::SegmentButton(text, page == id)) set_window_page(id);
    };
    button(kObject, "Selected object");
    button(kSettings, "Settings");
    button(kLayers, "Layers");
    button(kList, "All materials");
    if (open) kit::EndSegmented();
}

void draw_window(Shell& s) {
    follow_map(s);
    MaterialEditorUi& ui = material_editor_state();
    const ResourceId  before = ui.shown;
    poll_material_library(s.controller, ui);
    if (ui.shown != before) set_window_page(kSettings);   // a file or a saved material just arrived
    if (ui.shown != ResourceId{} && model::find_resource(s.controller.document(), ui.shown) == nullptr) ui.shown = {};   // deleted, or its making undone
    follow_selection(s);

    const std::string page(window_page().empty() ? std::string_view(kObject) : window_page());
    const float       width = ImGui::GetContentRegionAvail().x;
    const bool        beside = page != kList && width >= px(kListBeside);
    draw_pages(page, width);
    ImGui::Spacing();
    if (beside) {
        ImGui::BeginChild("lists", ImVec2(std::clamp(width * 0.32f, px(kLeastList), px(kMostList)), 0));
        draw_list(s);
        ImGui::EndChild();
        ImGui::SameLine(0, px(14));
    }
    const bool one = page == kSettings || page == kLayers;
    if (one && std::exchange(window_ui().scrolled_for, ui.shown) != ui.shown) ImGui::SetNextWindowScroll({0, 0});
    ImGui::BeginChild(page.c_str());
    draw_page(s, page);
    ImGui::EndChild();
}

const ToolWindowRegistration kMaterials{{.id = kTool, .title = "Materials", .icon = ICON_LC_PALETTE, .group = kToolsEdit, .order = 0, .size = {1000, 640},
                                         .least = {420, 320}, .body = draw_window, .beside_map = true}};

// ---- Paint on the map's bar

// The first material of the user's own that a selected object wears.
std::optional<ResourceId> own_material(Shell& s) {
    const std::vector<ui::MaterialSummary> own = ui::project_materials(s.controller);
    for (const std::vector<ui::EditorController::PropMaterialSlot>& slots : s.controller.prop_material_slots(s.controller.selection().actors())) {
        for (const ui::EditorController::PropMaterialSlot& slot : slots) {
            const auto at = std::ranges::find(own, slot.material, &ui::MaterialSummary::key);
            if (at != own.end()) return at->id;
        }
    }
    return std::nullopt;
}

void open_paint(Shell& s) {
    follow_map(s);
    if (const std::optional<ResourceId> own = own_material(s)) return show(s, *own, kLayers);
    if (s.controller.selection().actors().empty()) return show(s, material_editor_state().shown, kLayers);
    show(s, material_editor_state().shown, kObject);
    message(s, "This wears a material of the game. Press Paint beside it to get one of your own and paint on it.");
}

const BarRegistration kPaint{{.id = "bar.map.paint", .group = 3, .order = 3, .icon = ICON_LC_BRUSH, .label = "Paint", .run = open_paint, .if_room = true}};

}  // namespace

void open_material_editor(Shell& s, ResourceId material) { show(s, material, kSettings); }
void open_material_layers(Shell& s, ResourceId material) { show(s, material, kLayers); }

}  // namespace echo::shell

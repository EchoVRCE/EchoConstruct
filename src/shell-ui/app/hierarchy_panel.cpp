#include <algorithm>
#include "object_templates.hpp"
#include <cstdio>
#include <cstring>
#include <format>
#include <future>
#include <string>
#include <unordered_set>
#include <vector>

#include <echo/renderer/affine.hpp>
#include <echo/renderer/scene.hpp>
#include <imgui_internal.h>

#include <ui/app_jobs.hpp>
#include <ui/gizmo_style.hpp>
#include <ui/inspect_setup.hpp>
#include <ui/level_layers.hpp>
#include <ui/game_names.hpp>
#include <ui/id_name_snapshot.hpp>
#include <ui/mesh_source.hpp>
#include <ui/object_names.hpp>
#include <ui/scene_groups.hpp>
#include <ui/scene_rows.hpp>
#include <ui/light_defaults.hpp>
#include <ui/script_instances.hpp>
#include <unordered_map>

#include "commands.hpp"
#include <echo/persistence/backdrop_edits.hpp>
#include <echo/persistence/minted_name.hpp>

#include "arrange_menu.hpp"
#include "hierarchy_state.hpp"
#include "light_overlay.hpp"
#include "opening_card.hpp"
#include "panels.hpp"
#include "prefab_ui.hpp"
#include "user_hidden.hpp"
#include "scene_presets.hpp"
#include "scene_row_paint.hpp"
#include "volumetric_light_ui.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

using ui::ActorKind;
using ui::OutlineRow;

constexpr const char* kDragPayload = "EMK2_ACTORS";
constexpr u32         kNone = ui::HierarchyModel::kInvalid;

const char* kind_icon(ActorKind kind);

// UI_GIZMOS F13: a marker actor's row shows its gizmo's icon; mesh actors and folders keep their kind's.
const char* actor_icon(Shell& s, u32 index) {
    const ActorKind kind = s.outline[index].kind;
    if (kind == ActorKind::StaticMesh || kind == ActorKind::Prop || kind == ActorKind::Model
        || kind == ActorKind::AnimatedModel || kind == ActorKind::Group) {
        return kind_icon(kind);
    }
    const std::span<const ui::GizmoKind> gizmos = ui::scene_gizmos(s.controller);
    const char* icon = index < gizmos.size() ? ui::gizmo_style(gizmos[index]).icon : nullptr;
    return icon != nullptr && icon[0] != '\0' ? icon : kind_icon(kind);
}

// The script badge count, fetched only for rows drawn since the last document change.
std::size_t scripts_on(Shell& s, ActorId id) {
    static std::size_t                  seen = ~std::size_t{0};
    static std::unordered_map<u32, u32> counts;
    if (seen != s.controller.counters().publishes) {
        counts.clear();
        seen = s.controller.counters().publishes;
    }
    const auto [it, fresh] = counts.try_emplace(static_cast<u32>(id), 0u);
    if (fresh) it->second = static_cast<u32>(script::script_count_on(s.controller.document(), id));
    return it->second;
}

const char* kind_icon(ActorKind kind) {
    switch (kind) {
    case ActorKind::Point:         return ICON_LC_MAP_PIN;
    case ActorKind::Group:         return ICON_LC_GROUP;
    case ActorKind::StaticMesh:    return ICON_LC_CUBOID;
    case ActorKind::Prop:          return ICON_LC_BOX;
    case ActorKind::Model:         return ICON_LC_SHAPES;
    case ActorKind::AnimatedModel: return ICON_LC_PERSON_STANDING;
    case ActorKind::Effect:        return ICON_LC_SPARKLES;
    case ActorKind::Script:        return ICON_LC_FILE_CODE;
    case ActorKind::Event:         return ICON_LC_ZAP;
    case ActorKind::List:          return ICON_LC_LIST;
    case ActorKind::Disc:          return ICON_LC_DISC;
    case ActorKind::Camera:        return ICON_LC_VIDEO;
    case ActorKind::GrabPoint:     return ICON_LC_HAND;
    case ActorKind::UiPanel:       return ICON_LC_MONITOR;
    case ActorKind::Platform:      return ICON_LC_LAYERS;
    case ActorKind::LodRegion:     return ICON_LC_SCAN;
    case ActorKind::Team:          return ICON_LC_USERS;
    case ActorKind::Gameplay:      return ICON_LC_FLAG;
    case ActorKind::Count:         break;
    }
    return ICON_LC_BOX;
}

struct HierarchyState {
    ui::OutlineView         view;
    char                    search[128]{};
    std::vector<OutlineRow> rows;
    u64                     built_revision{~0ull};
    bool                    rows_dirty{true};
    std::vector<u8>         hidden_in_game;   // per actor, this frame: the game does not draw some of its meshes
    u32                     revealed{kNone};   // the selected actor the list last showed
    bool                    scroll_to_selected{};
    u32                     anchor{kNone};     // Shift-click range start, an actor index
    ActorId                 renaming{};
    bool                    rename_active{};
    bool                    rename_focus{};
    char                    rename_text[128]{};
    ScenePreset             preset{ScenePreset::All};   // the preset and material the rows were last narrowed by
    u64                     material{};
    std::size_t             narrowed_publishes{};      // the edit the narrowed rows were built after
};

HierarchyState g_state;
HierarchyShowButtons g_show_buttons;

ImVec2 item_centre() {
    const ImVec2 lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
    return ImVec2((lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f);
}

bool contains(const std::unordered_set<u32>& set, ActorId id) { return set.contains(static_cast<u32>(id)); }

ui::ActorVisibility& eye(Shell& s) { return s.controller.visibility(); }

void report(Shell& s, const Status& status) {
    for (const Diagnostic& d : status.diagnostics()) {
        if (d.severity != Severity::Info) log(s, d.severity == Severity::Warning ? LogLevel::Warning : LogLevel::Error, d.message);
    }
}

// Hidden by the eye or by Isolate: what the row's eye shows and turns back on.
bool own_hidden(Shell& s, ActorId id) { return contains(eye(s).hidden, id) || contains(eye(s).isolated, id); }

// Opens the folders and parents above `index` so the list can show it.
void reveal(Shell& s, u32 index) {
    const auto& actors = s.session().document().actors;
    const ui::HierarchyModel& tree = s.session().hierarchy();
    u32 root = index;
    for (std::size_t hops = 0; hops < actors.size() && actors[root].parent.has_value(); ++hops) {
        const u32 parent = tree.index_of(*actors[root].parent);
        if (parent == kNone) break;
        g_state.view.open_actors.insert(static_cast<u32>(actors[parent].id));
        root = parent;
    }
    const ui::OutlineEntry& entry = s.outline[root];
    g_state.view.open_folders.insert(ui::folder_key(entry.kind, 0));
    g_state.view.open_folders.insert(ui::folder_key(entry.kind, entry.mesh_group));
    g_state.rows_dirty = true;
    g_state.scroll_to_selected = true;
}

void update_rows(Shell& s) {
    if (g_state.built_revision != s.shown_revision()) {
        g_state.built_revision = s.shown_revision();
        g_state.rows_dirty = true;
    }
    if (s.selected != g_state.revealed) {
        g_state.revealed = s.selected;
        if (s.selected < s.outline.size()) reveal(s, s.selected);
    }
    const ScenePreset preset = scene_preset(s);
    const u64         material = scene_material(s);
    if (preset != g_state.preset || material != g_state.material) {
        g_state.preset = preset;
        g_state.material = material;
        g_state.rows_dirty = true;
    }
    g_state.view.narrowed = scene_narrowed(s);
    // Roles and materials follow edits; the cached sets make a rebuild O(actors).
    if (g_state.view.narrowed && g_state.narrowed_publishes != s.controller.counters().publishes) g_state.rows_dirty = true;
    if (!g_state.rows_dirty) return;
    g_state.rows_dirty = false;
    g_state.narrowed_publishes = s.controller.counters().publishes;
    ui::flatten_outline(s.outline, s.session().hierarchy(), s.session().document(), g_state.view, g_state.rows);
    if (g_state.view.narrowed) {
        std::erase_if(g_state.rows, [&](const OutlineRow& r) { return r.type == OutlineRow::Type::Actor && !scene_filter_keeps(s, r.value); });
    }
}

std::vector<ActorId> folder_actors(Shell& s, ActorKind kind, u32 mesh_group, bool whole_kind) {
    std::vector<ActorId> ids;
    const auto& actors = s.session().document().actors;
    for (u32 root : s.outline.grouped_roots()) {
        const ui::OutlineEntry& entry = s.outline[root];
        if (entry.kind == kind && (whole_kind || entry.mesh_group == mesh_group)) ids.push_back(actors[root].id);
    }
    return ids;
}

std::vector<ActorId> dragged_or_selected(Shell& s, ActorId id) {
    const ui::Selection& selection = s.controller.selection();
    if (!selection.contains(id)) return {id};
    return {selection.actors().begin(), selection.actors().end()};
}

void begin_rename(Shell& s, u32 index) {
    const ActorId id = s.session().document().actors[index].id;
    if (contains(eye(s).locked, id)) return;
    g_state.renaming = id;
    g_state.rename_active = true;
    g_state.rename_focus = true;
    std::snprintf(g_state.rename_text, sizeof g_state.rename_text, "%s", s.outline[index].label.c_str());
}

std::vector<std::pair<ActorId, ImVec2>> g_drawn_rows;   // this frame's actor rows, top to bottom, screen centres

// The modifiers held when an arrow key (not Tab) moved keyboard focus onto the last item this frame; the move lands a
// frame after the key, so the modifiers come from the move, not from what is held now.
std::optional<ImGuiKeyChord> arrow_landed_on_item() {
    const ImGuiContext& g = *GImGui;
    if (g.NavJustMovedToId == 0 || g.NavJustMovedToId != ImGui::GetItemID() || g.NavJustMovedToIsTabbing) return std::nullopt;
    return g.NavJustMovedToKeyMods;
}

void click_actor(Shell& s, u32 index, bool shift, bool ctrl) {
    const auto& actors = s.session().document().actors;
    const ActorId id = actors[index].id;
    if (ui::inspect::picking()) {
        ui::inspect::deliver_pick(id);
        return;
    }
    g_state.revealed = index;   // chosen here, so the list must not jump to it
    if (shift && g_state.anchor < actors.size()) {
        const auto row_of = [](u32 actor) {
            return std::find_if(g_state.rows.begin(), g_state.rows.end(), [actor](const OutlineRow& r) {
                return r.type == OutlineRow::Type::Actor && r.value == actor;
            });
        };
        auto from = row_of(g_state.anchor);
        auto to = row_of(index);
        if (from != g_state.rows.end() && to != g_state.rows.end()) {
            if (from > to) std::swap(from, to);
            std::vector<ActorId> range;
            for (auto it = from; it <= to; ++it) {
                if (it->type == OutlineRow::Type::Actor) range.push_back(actors[it->value].id);
            }
            s.controller.select(range, ctrl ? ui::SelectMode::Add : ui::SelectMode::Replace);
            return;
        }
    }
    g_state.anchor = index;
    s.controller.select(std::span<const ActorId>(&id, 1), ctrl ? ui::SelectMode::Toggle : ui::SelectMode::Replace);
}

void reparent(Shell& s, std::span<const ActorId> ids, ActorId parent) {
    const auto& actors = s.session().document().actors;
    const ui::HierarchyModel& tree = s.session().hierarchy();
    // Dropping onto yourself or your own descendant would make a loop.
    if (parent != ActorId{}) {
        u32 at = tree.index_of(parent);
        for (std::size_t hops = 0; at != kNone && hops <= actors.size(); ++hops) {
            if (std::find(ids.begin(), ids.end(), actors[at].id) != ids.end()) {
                log(s, LogLevel::Warning, ui_text("hierarchy.reparent.loop"));
                return;
            }
            at = actors[at].parent ? tree.index_of(*actors[at].parent) : kNone;
        }
    }
    report(s, s.controller.reparent(ids, parent));
}

bool accept_drop(Shell& s, ActorId parent) {
    if (!ImGui::BeginDragDropTarget()) return false;
    bool dropped = false;
    if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(kDragPayload)) {
        const auto* ids = static_cast<const ActorId*>(payload->Data);
        const std::size_t count = static_cast<std::size_t>(payload->DataSize) / sizeof(ActorId);
        reparent(s, std::span<const ActorId>(ids, count), parent);
        dropped = true;
    }
    ImGui::EndDragDropTarget();
    return dropped;
}

// `icon_and_id` is "<glyph>##<id>": the glyph is drawn, the whole string is the id.
bool icon_button(const char* icon_and_id, bool on, const char* tip_key) {
    char icon[8]{};
    const auto glyph_size = static_cast<std::size_t>(ImGui::FindRenderedTextEnd(icon_and_id) - icon_and_id);
    std::memcpy(icon, icon_and_id, std::min(glyph_size, sizeof icon - 1));
    return kit::IconButton(ui::shown_text(icon_and_id), ui::shown_text(icon), ui::shown_text(tip_key), on);
}

void folder_menu(Shell& s, const OutlineRow& row) {
    if (!ImGui::BeginPopupContextItem("##folder_menu")) return;
    const std::vector<ActorId> ids = folder_actors(s, row.kind, row.value, row.type == OutlineRow::Type::KindFolder);
    if (kit::MenuItem(kit::label(ICON_LC_MOUSE_POINTER_CLICK "  Select all"))) s.controller.select(ids, ui::SelectMode::Replace);
    item_tooltip("hierarchy.folder.select");
    if (kit::MenuItem(kit::label(ICON_LC_EYE_OFF "  Hide all"))) set_hidden(s, ids, true);
    if (kit::MenuItem(kit::label(ICON_LC_EYE "  Show all"))) set_hidden(s, ids, false);
    if (kit::MenuItem(kit::label(ICON_LC_LOCK "  Lock all"))) set_locked(s, ids, true);
    if (kit::MenuItem(kit::label(ICON_LC_LOCK_OPEN "  Unlock all"))) set_locked(s, ids, false);
    ImGui::EndPopup();
}

void actor_menu(Shell& s, u32 index) {
    const auto& actors = s.session().document().actors;
    const ActorId id = actors[index].id;
    if (!ImGui::BeginPopupContextItem("##actor_menu")) return;
    if (!s.controller.selection().contains(id)) s.controller.select(std::span<const ActorId>(&id, 1), ui::SelectMode::Replace);
    const std::vector<ActorId> ids = dragged_or_selected(s, id);
    const bool locked = contains(eye(s).locked, id);
    if (kit::MenuItem(kit::label(ICON_LC_PENCIL "  Rename"), kit::opt_text(ui_shortcut("hierarchy.rename")), false, kit::EnabledIf{!locked, "why.menu.locked"})) begin_rename(s, index);
    item_tooltip("hierarchy.rename");
    const bool hidden = own_hidden(s, id);
    if (kit::MenuItem(kit::label(hidden ? ICON_LC_EYE "  Show" : ICON_LC_EYE_OFF "  Hide"))) set_hidden(s, ids, !hidden);
    item_tooltip("hierarchy.eye");
    if (kit::MenuItem(kit::label(isolating(s) ? ICON_LC_SCAN "  Leave isolate" : ICON_LC_SCAN "  Isolate"))) isolate_selection(s);
    item_tooltip("hierarchy.isolate");
    if (kit::MenuItem(kit::label(locked ? ICON_LC_LOCK_OPEN "  Unlock" : ICON_LC_LOCK "  Lock"))) set_locked(s, ids, !locked);
    item_tooltip("hierarchy.lock");
    if (actors[index].parent.has_value() && kit::MenuItem(kit::label(ICON_LC_CORNER_LEFT_UP "  Move to top level"), nullptr, false, kit::EnabledIf{!locked, "why.menu.locked"})) {
        reparent(s, ids, ActorId{});
    }
    item_tooltip("hierarchy.unparent");
    ImGui::Separator();
    copy_menu_item(ICON_LC_COPY "  Copy name", ClipboardData(s.outline[index].label));
    copy_menu_item(ICON_LC_COPY "  Copy object id", ClipboardData(std::to_string(static_cast<u32>(id))));
    ImGui::Separator();
    draw_make_into_menu(s, ids);
    ImGui::Separator();
    draw_scene_group_items(s);
    ImGui::Separator();
    draw_edit_context_items(s);
    draw_arrange_submenu(s);
    ImGui::EndPopup();
}

void actor_tooltip(Shell& s, u32 index, bool name_cut) {
    if (!ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) return;
    const ui::OutlineEntry& entry = s.outline[index];
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24.f);
    if (name_cut) kit::TextUnformatted(kit::text(entry.label.c_str()));
    kit::Text(kit::format("%s  %s", actor_icon(s, index), std::string(ui::actor_kind_name(entry.kind)).c_str()));
    kit::TextColored(to_vec4(tok::text_dim), kit::format("%s", ui_text("kind." + std::string(ui::actor_kind_key(entry.kind)))));
    if (entry.mesh_group != 0) kit::TextColored(to_vec4(tok::text_dim), kit::format("%s %u", ui_text("hierarchy.mesh_group"), entry.mesh_group));
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

// One row. Returns nothing; every action it takes goes through the controller or the eye/lock sets.
void draw_row(Shell& s, const OutlineRow& row, float row_right, float button) {
    const ImGuiStyle& style = ImGui::GetStyle();
    const float indent = style.IndentSpacing;
    ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_SpanFullWidth | ImGuiTreeNodeFlags_OpenOnArrow
                               | ImGuiTreeNodeFlags_FramePadding | ImGuiTreeNodeFlags_NoTreePushOnOpen
                               | ImGuiTreeNodeFlags_AllowOverlap;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + indent * static_cast<float>(row.depth));

    if (row.type != OutlineRow::Type::Actor) {
        const bool kind_folder = row.type == OutlineRow::Type::KindFolder;
        const u64 key = ui::folder_key(row.kind, kind_folder ? 0 : row.value);
        const bool open = g_state.view.open_folders.contains(key);
        char label[160];
        if (kind_folder) {
            std::snprintf(label, sizeof label, "%s  %s", open ? ICON_LC_FOLDER_OPEN : ICON_LC_FOLDER,
                          std::string(ui::actor_kind_folder(row.kind)).c_str());
        } else {
            const std::string_view asset = s.outline.group_asset_name(row.kind, row.value);
            if (asset.empty()) {
                std::snprintf(label, sizeof label, "%s  %s %u", ICON_LC_BOXES,
                              std::string(ui::actor_kind_name(row.kind)).c_str(), row.value);
            } else {
                std::snprintf(label, sizeof label, "%s  %.*s (%s %u)", ICON_LC_BOXES, static_cast<int>(asset.size()),
                              asset.data(), std::string(ui::actor_kind_name(row.kind)).c_str(), row.value);
            }
        }
        // Kind and group pushed apart: folding the 64-bit key into one int made Props group 4 and the Scripts
        // folder the same ID (0x103 ^ 4 == 0x107), the "2 visible items with conflicting ID" error.
        ImGui::PushID(static_cast<int>(row.kind));
        ImGui::PushID(static_cast<int>(kind_folder ? 0 : row.value));
        ImGui::SetNextItemOpen(open, ImGuiCond_Always);
        ImGui::PushStyleColor(ImGuiCol_Text, kind_folder ? tok::text : tok::text_dim);
        const float label_left = ImGui::GetCursorScreenPos().x + ImGui::GetTreeNodeToLabelSpacing();
        kit::TreeNodeEx(kit::Id("folder"), flags, "");
        ImGui::PopStyleColor();
        if (ImGui::IsItemToggledOpen() || ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
            if (open) g_state.view.open_folders.erase(key);
            else g_state.view.open_folders.insert(key);
            g_state.rows_dirty = true;
        }
        // The count sits at the right edge: beside the label, "Prop 2" and 2 copies read as "Prop 22".
        char count[16];
        std::snprintf(count, sizeof count, "%u", row.count);
        const float count_x = ImGui::GetItemRectMax().x - ImGui::CalcTextSize(count).x - ImGui::GetStyle().FramePadding.x * 2.f;
        const float text_y = ImGui::GetItemRectMin().y + style.FramePadding.y;
        kit::AddText(ImGui::GetWindowDrawList(), ImVec2(count_x, text_y), tok::text_dim, kit::text(count));
        const ui::UserText shown = kit::text(label);
        const ImVec2       label_size = ImGui::CalcTextSize(shown.c_str());
        const float        label_right = count_x - style.ItemInnerSpacing.x;
        ImGui::PushStyleColor(ImGuiCol_Text, kind_folder ? tok::text : tok::text_dim);
        ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), ImVec2(label_left, text_y), ImVec2(label_right, text_y + label_size.y),
                                  label_right, label_right, shown.c_str(), nullptr, &label_size);
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
            if (kind_folder) kit::SetTooltip(kit::format("%s", ui_text("kind." + std::string(ui::actor_kind_key(row.kind)))));
            else if (label_left + label_size.x > label_right) kit::SetTooltip(shown);
        }
        accept_drop(s, ActorId{});
        folder_menu(s, row);
        ImGui::PopID();
        ImGui::PopID();
        return;
    }

    const u32 index = row.value;
    const auto& actors = s.session().document().actors;
    const ActorId id = actors[index].id;
    const ui::OutlineEntry& entry = s.outline[index];
    const bool selected = s.controller.selection().contains(id);
    const bool hidden = contains(eye(s).hidden_tree, id);
    const bool locked = contains(eye(s).locked, id);
    ImGui::PushID(static_cast<int>(id));

    const bakes::SurfaceState lighting = s.bake ? ui::surface_state(s.bake->status(), id) : bakes::SurfaceState::Current;
    const char* lighting_badge = lighting == bakes::SurfaceState::NeedsBake       ? "   " ICON_LC_SUN " needs bake"
                                 : lighting == bakes::SurfaceState::MayBeOutdated ? "   " ICON_LC_SUN " may be outdated"
                                                                                  : "";
    char label[256];
    if (const std::size_t scripts = scripts_on(s, id); scripts > 0) {
        std::snprintf(label, sizeof label, "%s  %s   " ICON_LC_FILE_CODE " %zu%s", actor_icon(s, index), entry.label.c_str(), scripts, lighting_badge);
    } else {
        std::snprintf(label, sizeof label, "%s  %s%s", actor_icon(s, index), entry.label.c_str(), lighting_badge);
    }
    if (g_state.rename_active && g_state.renaming == id) {
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetTreeNodeToLabelSpacing());
        ImGui::SetNextItemWidth(row_right - ImGui::GetCursorPosX() - button * 2.f);
        if (g_state.rename_focus) {
            ImGui::SetKeyboardFocusHere();
            g_state.rename_focus = false;
        }
        const bool typed = kit::CommitText(kit::label("##rename"), g_state.rename_text, sizeof g_state.rename_text);
        if (ImGui::IsItemDeactivated()) g_state.rename_active = false;
        item_tooltip("hierarchy.rename");
        if (typed) report(s, s.controller.rename_actor(id, g_state.rename_text));
        ImGui::PopID();
        return;
    }

    if (selected) flags |= ImGuiTreeNodeFlags_Selected;
    if (row.count == 0) flags |= ImGuiTreeNodeFlags_Leaf;
    const bool open = row.count > 0 && g_state.view.open_actors.contains(static_cast<u32>(id));
    if (row.count > 0) ImGui::SetNextItemOpen(open, ImGuiCond_Always);
    ImGui::PushStyleColor(ImGuiCol_Text, hidden ? tok::text_disabled : (entry.recovered || entry.renamed) ? tok::text : tok::text_dim);
    const float label_left = ImGui::GetCursorScreenPos().x + ImGui::GetTreeNodeToLabelSpacing();   // the item spans the row
    kit::TreeNodeEx(kit::Id("actor"), flags, kit::format("%s", ""));
    const ImVec2 row_min = ImGui::GetItemRectMin();
    const ImVec2 row_max = ImGui::GetItemRectMax();
    g_drawn_rows.emplace_back(id, ImVec2((row_min.x + row_max.x) * 0.5f, (row_min.y + row_max.y) * 0.5f));
    const bool ghost = index < g_state.hidden_in_game.size() && g_state.hidden_in_game[index] != 0;
    const std::string kind_name = entry.recovered || entry.renamed ? std::string(ui::actor_kind_name(entry.kind)) : std::string();
    const float text_y = row_min.y + style.FramePadding.y;
    const float icons_left = ImGui::GetWindowPos().x - ImGui::GetScrollX() + row_right - button * (ghost ? 3.f : 2.f);
    const ImVec2 label_size = ImGui::CalcTextSize(label);
    const RowTextLayout text = row_text_layout(label_left, icons_left, label_size.x,
                                               kind_name.empty() ? 0.f : ImGui::CalcTextSize(kind_name.c_str()).x,
                                               style.ItemInnerSpacing.x * 2.f);
    ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), ImVec2(label_left, text_y),
                              ImVec2(text.name_right_limit, text_y + label_size.y), text.name_right_limit,
                              text.name_right_limit, label, nullptr, &label_size);
    ImGui::PopStyleColor();
    if (text.kind_shown) kit::AddText(ImGui::GetWindowDrawList(), ImVec2(text.kind_left, text_y), tok::text_dim, kit::text(kind_name.c_str()));
    if (has_blocking_need(s, id)) {
        const ImVec2 mark_size = ImGui::CalcTextSize("!");
        const ImVec2 mark(icons_left - mark_size.x - style.ItemInnerSpacing.x, text_y);
        kit::AddText(ImGui::GetWindowDrawList(), mark, tok::error, "!");
        if (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(mark, ImVec2(mark.x + mark_size.x, mark.y + mark_size.y)))
            kit::SetTooltip(kit::format("%s", "This object needs setting up before Export. Select it: the Inspector lists what it needs."));
    }
    if (ImGui::IsItemToggledOpen()) {
        if (open) g_state.view.open_actors.erase(static_cast<u32>(id));
        else g_state.view.open_actors.insert(static_cast<u32>(id));
        g_state.rows_dirty = true;
    } else if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
        click_actor(s, index, ImGui::GetIO().KeyShift, ImGui::GetIO().KeyCtrl);
    } else if (const std::optional<ImGuiKeyChord> mods = arrow_landed_on_item();
               mods && (*mods & ImGuiMod_Ctrl) == 0 && !ui::inspect::picking()) {
        click_actor(s, index, (*mods & ImGuiMod_Shift) != 0, false);   // Ctrl+arrow moves the focus only
    }
    if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) begin_rename(s, index);
    actor_tooltip(s, index, text.name_cut);

    if (!locked && ImGui::BeginDragDropSource()) {
        const std::vector<ActorId> ids = dragged_or_selected(s, id);
        ImGui::SetDragDropPayload(kDragPayload, ids.data(), ids.size() * sizeof(ActorId));
        if (ids.size() == 1) kit::Text(kit::format("%s  %s", ICON_LC_MOVE, entry.label.c_str()));
        else kit::Text(kit::format("%s  %zu objects", ICON_LC_MOVE, ids.size()));
        ImGui::EndDragDropSource();
    }
    if (!locked) accept_drop(s, id);
    actor_menu(s, index);

    const bool row_hovered = ImGui::IsMouseHoveringRect(row_min, row_max) && ImGui::IsWindowHovered();
    const bool row_own_hidden = own_hidden(s, id);
    if (ghost) {
        ImGui::SameLine(row_right - button * 3.f);
        ImGui::AlignTextToFramePadding();
        kit::TextColored(to_vec4(tok::warn), kit::format("%s", ICON_LC_GHOST));
        item_tooltip("hierarchy.hidden_in_game");
    }
    if (row_hovered || row_own_hidden || locked) {
        ImGui::SameLine(row_right - button * 2.f);
        if (row_hovered || row_own_hidden) {
            if (icon_button(row_own_hidden ? ICON_LC_EYE_OFF "##eye" : ICON_LC_EYE "##eye", row_own_hidden, "hierarchy.eye")) {
                set_hidden(s, dragged_or_selected(s, id), !row_own_hidden);
            }
        } else {
            ImGui::Dummy(ImVec2(button, button));
        }
        ImGui::SameLine(0.f, 0.f);
        if (row_hovered || locked) {
            if (icon_button(locked ? ICON_LC_LOCK "##lock" : ICON_LC_LOCK_OPEN "##lock", locked, "hierarchy.lock")) {
                set_locked(s, dragged_or_selected(s, id), !locked);
            }
        }
    }
    ImGui::PopID();
}

void draw_toolbar(Shell& s) {
    const float button = ImGui::GetFrameHeight();
    const bool filtered = g_state.view.hidden_kinds != 0 || !g_state.view.group_by_kind || scene_material(s) != 0;
    ImGui::SetNextItemWidth(-(button + ImGui::GetStyle().ItemSpacing.x));
    kit::InputTextWithHint(kit::label("##search"), ICON_LC_SEARCH "  Search", g_state.search, sizeof g_state.search);
    item_tooltip("hierarchy.search");
    if (g_state.view.search != g_state.search) {
        g_state.view.search = g_state.search;
        g_state.rows_dirty = true;
    }
    ImGui::SameLine();
    if (kit::IconButton("##filter", ICON_LC_FILTER, "hierarchy.filter", filtered)) ImGui::OpenPopup("hierarchy_filter");
    // Hiding is explicit and always counted, so nothing goes missing without a way back.
    if (const u32 hidden = hidden_count(s); hidden > 0 || isolating(s)) {
        ImGui::AlignTextToFramePadding();
        kit::TextColored(ImGui::ColorConvertU32ToFloat4(tok::accent), kit::format(ICON_LC_EYE_OFF "  %u hidden", hidden));
        ImGui::SameLine();
        if (isolating(s)) {
            if (kit::Button("Leave isolate", kit::Kind::Secondary, kit::Size::Sm)) isolate_selection(s);
            item_tooltip("hierarchy.isolate");
            ImGui::SameLine();
        }
        if (kit::Button("Show all", kit::Kind::Secondary, kit::Size::Sm)) show_all(s);
        item_tooltip("hierarchy.show_all");
    }

    const ScenePreset preset = scene_preset(s);
    const auto        tint = [&](ScenePreset chip) {
        const bool on = preset == chip;
        if (on) ImGui::PushStyleColor(ImGuiCol_Text, tok::accent);
        return on;
    };
    const auto untint = [](bool on) {
        if (on) ImGui::PopStyleColor();
    };
    bool on = tint(ScenePreset::All);
    if (kit::Button("All", kit::Kind::Secondary, kit::Size::Sm)) set_scene_preset(s, ScenePreset::All);
    untint(on);
    item_tooltip("hierarchy.preset.all");
    ImGui::SameLine();
    on = tint(ScenePreset::GameplayOnly);
    if (kit::Button("Gameplay", kit::Kind::Secondary, kit::Size::Sm)) set_scene_preset(s, ScenePreset::GameplayOnly);
    untint(on);
    item_tooltip("hierarchy.preset.gameplay");
    ImGui::SameLine();
    on = tint(ScenePreset::Lights);
    if (kit::Button("Lights", kit::Kind::Secondary, kit::Size::Sm)) set_scene_preset(s, ScenePreset::Lights);
    untint(on);
    item_tooltip("hierarchy.preset.lights");
    ImGui::SameLine();
    on = tint(ScenePreset::Sounds);
    if (kit::Button("Sounds", kit::Kind::Secondary, kit::Size::Sm)) set_scene_preset(s, ScenePreset::Sounds);
    untint(on);
    item_tooltip("hierarchy.preset.sounds");

    if (!ImGui::BeginPopup("hierarchy_filter")) return;
    if (kit::Checkbox(kit::label("Group by type"), &g_state.view.group_by_kind)) g_state.rows_dirty = true;
    item_tooltip("hierarchy.group_by_type");
    ImGui::Separator();
    kit::TextDisabled(kit::format("%s", ui_text("hierarchy.filter.show")));
    for (std::size_t k = 0; k < ui::kActorKindCount; ++k) {
        const auto kind = static_cast<ActorKind>(k);
        const u32 count = s.outline.actors_of_kind(kind);
        if (count == 0) continue;
        const u32 bit = 1u << k;
        bool shown = (g_state.view.hidden_kinds & bit) == 0;
        char label[96];
        std::snprintf(label, sizeof label, "%s  %s  (%u)", kind_icon(kind),
                      std::string(ui::actor_kind_folder(kind)).c_str(), count);
        if (kit::Checkbox(kit::gated_label(label), &shown)) {
            g_state.view.hidden_kinds ^= bit;
            g_state.rows_dirty = true;
        }
    }
    const auto show_kinds = [](bool every) {
        static_assert(ui::kActorKindCount < 32);
        g_state.view.hidden_kinds = every ? 0u : (1u << ui::kActorKindCount) - 1u;
        g_state.rows_dirty = true;
    };
    if (kit::Button("Show every type")) show_kinds(true);
    g_show_buttons.every = item_centre();
    ImGui::SameLine();
    if (kit::Button("Show none")) show_kinds(false);
    g_show_buttons.none = item_centre();
    ImGui::Separator();
    const u64   material = scene_material(s);
    std::string label = material == 0 ? std::string("Any material") : scene_material_name(s, material);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14.f);
    if (kit::BeginCombo(kit::label("Material"), kit::opt_text(label.c_str()))) {
        if (kit::Selectable(kit::label("Any material"), material == 0)) set_scene_material(s, 0);
        for (const ui::MaterialUse& use : ui::level_materials(s.controller)) {
            label = std::format("{}  ({})", scene_material_name(s, use.material), use.actors);
            ImGui::PushID(&use);
            if (kit::Selectable(kit::gated_label(label.c_str()), use.material == material)) set_scene_material(s, use.material);
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    item_tooltip("hierarchy.material");
    ImGui::Separator();
    if (kit::Selectable(kit::label(ICON_LC_CHEVRONS_DOWN_UP "  Collapse all"))) {
        g_state.view.open_folders.clear();
        g_state.view.open_actors.clear();
        g_state.rows_dirty = true;
    }
    item_tooltip("hierarchy.collapse");
    ImGui::EndPopup();
}

const char* light_icon(const model::SceneLight& light) {
    const model::LightFields f = model::read_fields(light);
    if (f.kind == LightKind::Spot) return ICON_LC_FLASHLIGHT;
    if (f.kind == LightKind::Directional) return f.sun ? ICON_LC_SUN : ICON_LC_SUN_MEDIUM;
    return ICON_LC_LIGHTBULB;
}

void light_menu(Shell& s, LightId id) {
    if (!ImGui::BeginPopupContextItem("##light_menu")) return;
    if (!s.controller.selection().contains_light(id)) s.controller.select_light(id, false);
    const std::vector<LightId> chosen(s.controller.selection().lights().begin(), s.controller.selection().lights().end());
    if (kit::MenuItem(kit::label(ICON_LC_COPY "  Duplicate"), "Ctrl+D")) {
        const Result<std::vector<LightId>> copies = s.controller.duplicate_lights(chosen, light_duplicate_aside(s, chosen));
        report(s, Status(std::vector<Diagnostic>(copies.diagnostics().begin(), copies.diagnostics().end())));
    }
    if (kit::MenuItem(kit::label(ICON_LC_TRASH_2 "  Delete"), "Del")) report(s, s.controller.delete_lights(chosen));
    ImGui::EndPopup();
}

// A row of a clipped list. It must be exactly the height its ImGuiListClipper is given: a bare Selectable is
// only a text line tall, so the clipper fills the view with too few rows and the list shrinks as it scrolls.
bool clipped_row_selectable(const char* label, bool selected, float row_height) {
    ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.f, 0.5f));
    const bool pressed = kit::Selectable(kit::gated_label(label), selected, ImGuiSelectableFlags_SpanAllColumns, ImVec2(0.f, row_height));
    ImGui::PopStyleVar();
    return pressed;
}

// §7.3: the level's lights in their own group, in row order (the order the game reads them).
void draw_lights_group(Shell& s, float row_height) {
    const auto& lights = s.session().document().lights;
    const std::string title = std::string(ICON_LC_LIGHTBULB "  Lights (") + std::to_string(lights.size()) + ")###lights_group";
    if (!kit::TreeNodeEx(kit::label(title.c_str()), ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_SpanFullWidth | ImGuiTreeNodeFlags_FramePadding)) {
        return;
    }
    if (lights.empty()) kit::TextDisabled("No lights yet. Right-click the viewport > Add Light, or use the Content panel's Lights row.");
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(lights.size()), row_height);
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const model::SceneLight& light = lights[static_cast<std::size_t>(i)];
            ImGui::PushID(static_cast<int>(static_cast<u32>(light.id)));
            const bool selected = s.controller.selection().contains_light(light.id);
            std::string label = std::string(light_icon(light)) + "  " + light.name;
            if (light.attached_to) label += "  " ICON_LC_LINK;
            if (model::use_of(light) == model::LightUse::BakedOnly) label += "  (baked only)";
            if (clipped_row_selectable(label.c_str(), selected, row_height)) {
                const bool add = ImGui::GetIO().KeyCtrl;
                if (add && selected) {
                    std::vector<LightId> keep;
                    for (LightId other : s.controller.selection().lights()) if (other != light.id) keep.push_back(other);
                    s.controller.clear_selection();
                    for (LightId other : keep) s.controller.select_light(other, true);
                } else {
                    s.controller.select_light(light.id, add);
                }
            } else if (const std::optional<ImGuiKeyChord> mods = arrow_landed_on_item(); mods && (*mods & ImGuiMod_Ctrl) == 0) {
                s.controller.select_light(light.id, (*mods & ImGuiMod_Shift) != 0);
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
                kit::SetTooltip(kit::format("%s light, used %s.%s", ui::light_kind_word(light).c_str(),
                                  ui::light_use_words(model::use_of(light)).c_str(),
                                  light.attached_to ? " It follows the object it is attached to." : ""));
            }
            light_menu(s, light.id);
            ImGui::PopID();
        }
    }
    ImGui::TreePop();
}

// W2 SCENE: the project's named groups. A row selects its members; Ungroup forgets the group, not the objects.
void draw_groups_group(Shell& s, float row_height) {
    const ui::SceneProjectData& data = ui::scene_data(s.controller);
    if (data.groups.empty()) return;
    const std::string title = std::string(ICON_LC_GROUP "  Groups (") + std::to_string(data.groups.size()) + ")###groups_group";
    if (!kit::TreeNodeEx(kit::label(title.c_str()), ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_SpanFullWidth | ImGuiTreeNodeFlags_FramePadding)) {
        return;
    }
    std::string forget;   // removed after the loop: the list must not change under it
    for (const ui::SceneGroup& group : data.groups) {
        ImGui::PushID(group.name.c_str());
        const std::string label = std::format("{}  {}  ({})", ICON_LC_BOXES, group.name, group.members.size());
        if (clipped_row_selectable(label.c_str(), false, row_height)) select_group(s, group.name);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) kit::SetTooltip(kit::format("%s", ui_text("hierarchy.group_row")));
        if (ImGui::BeginPopupContextItem("##group_menu")) {
            if (kit::MenuItem(kit::label(ICON_LC_UNGROUP "  Ungroup"))) forget = group.name;
            item_tooltip("scene.ungroup");
            ImGui::EndPopup();
        }
        ImGui::PopID();
    }
    ImGui::TreePop();
    if (!forget.empty()) {
        const Status removed = ui::remove_group(s.controller, forget);
        for (const Diagnostic& d : removed.diagnostics()) log(s, LogLevel::Warning, d.message);
        if (removed.ok()) log(s, LogLevel::Info, "Ungrouped " + forget + ". The objects stay where they are.");
    }
}

// What the backdrop pieces are called: after their material, numbered where several have one. Built again when the map or
// its number of pieces changes.
std::span<const std::string> backdrop_names(Shell& s, std::span<const render::LiveScene::BackdropDraw> draws) {
    static std::vector<std::string> names;
    static u64                      built_for = 0;
    if (names.size() == draws.size() && built_for == s.shown_revision()) return names;
    built_for = s.shown_revision();
    names.clear();
    std::unordered_map<std::string, u32> used, seen;
    for (const auto& draw : draws) {
        const std::string_view material = s.session().names().lookup(draw.material);
        ++used[names.emplace_back(material.empty() ? std::string("Backdrop piece") : ui::plain_object_name(material))];
    }
    for (std::string& name : names) {
        if (used.at(name) > 1) name += " " + std::to_string(++seen[name]);
    }
    return names;
}

// BACKDROP: the level's backdrop pieces (its scene mesh list), which belong to no actor. A row selects the piece for
// the Inspector, where it can be hidden; a hidden piece stays listed so it can be shown again.
void draw_backdrop_group(Shell& s, float row_height) {
    if (s.renderer == nullptr) return;
    const std::vector<render::LiveScene::BackdropDraw> draws = s.renderer->live_scene().backdrop_draws();
    const model::Document&                             doc = s.controller.document();
    std::vector<u32>                                   listed;   // deleted pieces are not
    for (u32 i = 0; i < draws.size(); ++i) {
        if (!persist::is_deleted(doc, draws[i].piece)) listed.push_back(i);
    }
    if (listed.empty()) return;
    static scene_row::Fold fold;
    bool&                  open = fold.in(s.controller.document_generation());
    ImGui::PushID("backdrop_group");
    (void)scene_row::draw_heading("Level backdrop", listed.size(), open, row_height);
    item_tooltip("view.layer.backdrop");
    if (!open) return ImGui::PopID();
    // BACKDEL1: Ctrl toggles a piece, Shift takes the run from the last plain click.
    static u32                              anchor = 0;
    const std::optional<ui::SceneObjectRef> object = s.controller.selection().scene_object();
    const std::vector<ui::BackdropPick>     held(s.controller.selection().backdrop().begin(), s.controller.selection().backdrop().end());
    const std::span<const std::string>      names = backdrop_names(s, draws);
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(listed.size()), row_height);
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            const u32 i = listed[static_cast<std::size_t>(row)];
            ImGui::PushID(static_cast<int>(i));
            const bool selected = (object && object->type == ui::SceneObjectRef::Type::BackdropDraw && object->index == i)
                                  || std::ranges::find(held, draws[i].piece, &ui::BackdropPick::piece) != held.end();
            const bool              hidden = std::ranges::binary_search(doc.hidden_backdrop, draws[i].piece);
            const scene_row::RowBox box = scene_row::row_box(selected, row_height);
            scene_row::draw_entry(box, row_height, 26.f, ICON_LC_MOUNTAIN, names[i].c_str(), false, hidden);
            if (box.pressed) {
                const ImGuiIO& io = ImGui::GetIO();
                std::vector<ui::BackdropPick> picks;
                if (io.KeyShift && anchor < draws.size()) {
                    for (u32 j = std::min(anchor, i); j <= std::max(anchor, i); ++j) {
                        if (j != i && !persist::is_deleted(doc, draws[j].piece)) picks.push_back({j, draws[j].piece});
                    }
                } else {
                    anchor = i;
                }
                picks.push_back({i, draws[i].piece});
                const ui::SelectMode mode = io.KeyShift ? (io.KeyCtrl ? ui::SelectMode::Add : ui::SelectMode::Replace)
                                            : io.KeyCtrl ? ui::SelectMode::Toggle
                                                         : ui::SelectMode::Replace;
                s.controller.select_backdrop(picks, mode);
            }
            ImGui::PopID();
        }
    }
    ImGui::PopID();
}

struct LayerLoader {
    ui::LayerRequest           request;
    std::future<ui::LayerLoad> pending;
};
LayerLoader g_layer_loader;

// The objects of another level under the names, and in the order, its own Scene list would give them.
struct LayerObjects {
    std::shared_ptr<const model::Document> doc;
    std::vector<std::string>               names;   // per object
    std::vector<u32>                       order;
};
const LayerObjects& layer_objects(Shell& s, const ui::LevelLayer& layer) {
    static std::vector<LayerObjects> built;
    std::erase_if(built, [&](const LayerObjects& b) {
        return std::ranges::none_of(s.session().layers(), [&](const ui::LevelLayer& l) { return l.doc == b.doc; });
    });
    if (const auto found = std::ranges::find(built, layer.doc, &LayerObjects::doc); found != built.end()) return *found;
    ui::HierarchyModel hierarchy;
    hierarchy.rebuild(*layer.doc);
    ui::ActorOutline outline;
    outline.rebuild(*layer.doc, s.session().names(), hierarchy, ui::EditorLabels{}, s.controller.validation().mode());
    LayerObjects made{layer.doc, {}, {}};
    for (u32 i = 0; i < outline.size(); ++i) made.names.push_back(outline[i].label);
    made.order = ui::order_names(made.names).order;
    return built.emplace_back(std::move(made));
}

// "Combat: Dyson" for a level the Maps page offers, else the words of its file name: "mpl_combat_warroom" is "Combat warroom".
std::string layer_title(std::string_view level) {
    if (level.starts_with("r14_glb_global")) return level.ends_with("_root") ? "Shared by all maps, base" : "Shared by all maps";
    std::string title = level_display_name(level);
    return title == level ? ui::plain_object_name(level) : title;
}

// What the viewport was last given of the session's layers. A layer's scene is built once per load; a toggle
// only re-sends the visible ones.
struct ViewportLayers {
    std::vector<std::shared_ptr<const model::Document>> docs;
    std::vector<render::LiveScene::LayerScene>          scenes;
    std::vector<u8>                                     shown;
};
ViewportLayers g_viewport_layers;

// The objects of one other level, listed to be read and not to be picked.
void draw_layer_objects(Shell& s, const ui::LevelLayer& layer, const std::string& title, float row_height) {
    const LayerObjects& objects = layer_objects(s, layer);
    ImGuiListClipper    clipper;
    clipper.Begin(static_cast<int>(objects.order.size()), row_height);
    while (clipper.Step()) {
        for (int a = clipper.DisplayStart; a < clipper.DisplayEnd; ++a) {
            const std::string& label = objects.names[objects.order[static_cast<std::size_t>(a)]];
            ImGui::PushID(a);
            const scene_row::RowBox box = scene_row::row_box(false, row_height);
            scene_row::draw_entry(box, row_height, 44.f, ICON_LC_LOCK, label.c_str(), true, false);
            if (box.pressed) log(s, LogLevel::Info, label + " is in " + title + ", which you can't change here.");
            ImGui::PopID();
        }
    }
}

// The family layers (EditorSession::layers): dimmed, locked, never selectable; each with an eye (drawn in the
// viewport) and a bake toggle (traced as shadow-casting, bouncing geometry by the lighting bake).
void draw_layers_group(Shell& s, float row_height) {
    ui::EditorSession&                 session = s.session();
    const std::vector<ui::LevelLayer>& layers = session.layers();
    if (layers.empty()) return;
    static scene_row::Fold                 fold;
    static std::unordered_set<std::string> open_levels;
    bool&                                  open = fold.in(s.controller.document_generation());
    ImGui::PushID("layers_group");
    (void)scene_row::draw_heading("Other levels", layers.size(), open, row_height);
    item_tooltip("hierarchy.layers");
    for (std::size_t i = 0; open && i < layers.size(); ++i) {
        const ui::LevelLayer& layer = layers[i];
        const std::string     title = layer_title(layer.name);
        const float           top = ImGui::GetCursorPosY();
        ImGui::PushID(static_cast<int>(i));
        const scene_row::RowBox box = scene_row::row_box(false, row_height);
        bool                    listed = open_levels.contains(layer.name);
        if (box.pressed) {
            listed = !listed;
            if (listed) open_levels.insert(layer.name);
            else open_levels.erase(layer.name);
        }
        item_tooltip("hierarchy.layer_row");
        const bool  marks = box.hovered || !layer.visible;
        const float y = scene_row::text_y(box.min.y, row_height);
        const float right = scene_row::draw_count(box, y, marks ? ImGui::GetFrameHeight() * (box.hovered ? 2.f : 1.f) : 0.f, layer.doc->actors.size());
        scene_row::draw_arrow(box, y, listed, 24.f);
        scene_row::draw_name(ImVec2(box.min.x + px(42), y), right, title.c_str(), layer.visible ? tok::text : tok::text_disabled, !layer.visible);
        if (box.hovered && scene_row::draw_mark(box, 1, "##bake", layer.in_bake ? ICON_LC_SUN : ICON_LC_SUN_DIM, "hierarchy.layer_bake", layer.in_bake)) {
            session.set_layer_in_bake(i, !layer.in_bake);
            if (s.bake) s.bake->on_document_changed();
            log(s, LogLevel::Info, title + (layer.in_bake ? " now casts shadows and bounces light on your map. Finish lighting to see it."
                                                          : " no longer casts shadows or bounces light on your map. Finish lighting to see it."));
        }
        if (marks && scene_row::draw_mark(box, 0, "##eye", layer.visible ? ICON_LC_EYE : ICON_LC_EYE_OFF, "hierarchy.layer_eye", !layer.visible)) {
            session.set_layer_visible(i, !layer.visible);
        }
        ImGui::SetCursorPosY(top + row_height);   // the marks moved it
        if (listed) draw_layer_objects(s, layer, title, row_height);
        ImGui::PopID();
    }
    ImGui::PopID();
}

void draw_hierarchy(Shell& s) {
    g_drawn_rows.clear();
    if (!s.session().is_open()) {
        empty_hint(ICON_LC_LIST_TREE, ui_text("hierarchy.empty"));
        return;
    }
    if (s.outline.size() != s.session().document().actors.size()) return;   // rebuilt on the next delta
    draw_toolbar(s);
    update_rows(s);
    if (s.renderer) g_state.hidden_in_game = s.renderer->actors_hidden_in_game();
    else g_state.hidden_in_game.clear();

    if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && ImGui::IsKeyPressed(ImGuiKey_F2, false)
        && s.selected < s.outline.size() && !g_state.rename_active) {
        begin_rename(s, s.selected);
    }

    ImGui::PushStyleColor(ImGuiCol_ChildBg, tok::bg_panel);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 0.f));
    if (ImGui::BeginChild("##rows", ImVec2(0, 0), ImGuiChildFlags_None)) {
        const float row_height = ImGui::GetFrameHeight();
        const float button = row_height;
        const float row_right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
        if (g_state.scroll_to_selected) {
            g_state.scroll_to_selected = false;
            const auto it = std::find_if(g_state.rows.begin(), g_state.rows.end(), [&](const OutlineRow& r) {
                return r.type == OutlineRow::Type::Actor && r.value == s.selected;
            });
            if (it != g_state.rows.end()) {
                const float y = row_height * static_cast<float>(it - g_state.rows.begin());
                const float view_top = ImGui::GetScrollY();
                const float view_height = ImGui::GetWindowHeight();
                if (y < view_top || y + row_height > view_top + view_height) {
                    ImGui::SetScrollY(std::max(0.f, y - (view_height - row_height) * 0.5f));
                }
            }
        }

        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(g_state.rows.size()), row_height);
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                draw_row(s, g_state.rows[static_cast<std::size_t>(i)], row_right, button);
            }
        }
        if (g_state.rows.empty()) {
            kit::TextDisabled(kit::format("%s", ui_text(g_state.view.filtering() ? "hierarchy.no_match" : "hierarchy.no_actors")));
        }
        draw_groups_group(s, row_height);
        draw_sets_group(s);
        // A preset or material filter narrows the list to objects; the other groups show only where they fit it.
        const bool every = !scene_narrowed(s);
        if (every || (scene_preset(s) == ScenePreset::Lights && scene_material(s) == 0)) {
            draw_lights_group(s, row_height);
            draw_volumetric_lights_group(s, row_height);
        }
        if (every) {
            draw_backdrop_group(s, row_height);
            draw_layers_group(s, row_height);
        }
        // The empty space below the list takes a drop too: it moves the dragged objects to the top level.
        const ImVec2 rest = ImGui::GetContentRegionAvail();
        ImGui::InvisibleButton("##top_level", ImVec2(std::max(rest.x, 1.f), std::max(rest.y, row_height)));
        accept_drop(s, ActorId{});
        if (ImGui::IsItemClicked(ImGuiMouseButton_Left) && !ImGui::GetIO().KeyCtrl) s.controller.clear_selection();
        draw_hierarchy_space_menu(s);
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
}

}  // namespace

void draw_scene_group_items(Shell& s) {
    const bool any = s.session().is_open() && !s.controller.selection().empty();
    if (kit::MenuItem(kit::label(ICON_LC_GROUP "  Group selection"), "Ctrl+G", false, kit::EnabledIf{any, "why.menu.select_first"})) group_selection(s);
    item_tooltip("scene.group");
    if (kit::MenuItem(kit::label(ICON_LC_UNGROUP "  Ungroup"), "Ctrl+Shift+G", false, kit::EnabledIf{any && selection_grouped(s), "why.menu.select_group"})) ungroup_selection(s);
    item_tooltip("scene.ungroup");
    if (kit::MenuItem(kit::label(ICON_LC_COPY_CHECK "  Select similar"), nullptr, false, kit::EnabledIf{any, "why.menu.select_first"})) select_similar(s, ui::SimilarBy::Type);
    item_tooltip("scene.similar");
    if (kit::MenuItem(kit::label(ICON_LC_PALETTE "  Select same material"), nullptr, false, kit::EnabledIf{any, "why.menu.select_first"})) select_similar(s, ui::SimilarBy::Material);
    item_tooltip("scene.same_material");
}

namespace {

const PanelRegistration kHierarchyPanel{{
    .id = "Hierarchy",
    .title = "Scene",
    .icon = ICON_LC_LIST_TREE,
    .slot = DockSlot::Left,
    .order = 0,
    .body = draw_hierarchy,
}};

}  // namespace

const char* scene_row_icon(Shell& s, u32 actor_index) { return actor_icon(s, actor_index); }
const char* light_row_icon(const model::SceneLight& light) { return light_icon(light); }
void        draw_level_parts(Shell& s, float row_height) {
    draw_backdrop_group(s, row_height);
    draw_layers_group(s, row_height);
}

bool actor_hidden(const Shell& s, ActorId id) { return contains(s.controller.visibility().hidden_tree, id); }
bool actor_locked(const Shell& s, ActorId id) { return contains(s.controller.visibility().locked, id); }

std::string layer_hit_text(Shell& s, const render::PickHit& hit) {
    const std::vector<ui::LevelLayer>& layers = s.session().layers();
    if (hit.layer >= layers.size() || !s.renderer) return "That is in another level, read-only.";
    const ui::LevelLayer&    layer = layers[hit.layer];
    const render::SceneData& scene = s.renderer->live_scene().scene();
    std::string              what = "That";
    if (hit.placement < scene.placement_actor.size() && scene.placement_actor[hit.placement] < scene.actor_ids.size()) {
        const ActorId id = scene.actor_ids[scene.placement_actor[hit.placement]];
        const auto    actor = std::ranges::find(layer.doc->actors, id, &model::Actor::id);
        if (actor != layer.doc->actors.end()) what = layer_objects(s, layer).names[static_cast<std::size_t>(actor - layer.doc->actors.begin())];
    }
    return what + " is in " + layer_title(layer.name) + ", which you can't change here.";
}

bool sync_viewport_layers(Shell& s) {
    if (!s.renderer) return false;
    const std::vector<ui::LevelLayer>& layers = s.session().layers();
    ViewportLayers& cache = g_viewport_layers;
    bool rebuilt = layers.size() != cache.docs.size();
    for (std::size_t i = 0; !rebuilt && i < layers.size(); ++i) rebuilt = layers[i].doc != cache.docs[i];
    if (rebuilt) {
        cache.docs.clear();
        for (const ui::LevelLayer& layer : layers) cache.docs.push_back(layer.doc);
        cache.scenes = ui::viewport_layers(s.session().corpus(), layers);
    }
    std::vector<u8> shown;
    for (const ui::LevelLayer& layer : layers) shown.push_back(layer.visible ? 1 : 0);
    const bool any_shown = std::ranges::find(shown, u8{1}) != shown.end();
    // A level load (set_scene) drops the renderer's layers; they go back once the new scene is up.
    const bool dropped = any_shown && s.renderer->live_scene().layer_count() == 0;
    if (!rebuilt && !dropped && shown == cache.shown) return false;
    cache.shown = shown;
    std::vector<render::LiveScene::LayerScene> visible;
    for (std::size_t i = 0; i < layers.size(); ++i) {
        if (shown[i] != 0) visible.push_back(cache.scenes[i]);
    }
    s.renderer->set_layers(std::move(visible));
    return true;
}

void tick_layers(Shell& s) {
    LayerLoader& loader = g_layer_loader;
    ui::EditorSession& session = s.session();
    if (loader.pending.valid()) {
        if (loader.pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        ui::LayerLoad load = loader.pending.get();
        foundation::fill_names(load.notes);
        const bool current = session.layer_request() == loader.request;
        if (current) {
            for (const Diagnostic& d : load.notes) log(s, LogLevel::Warning, d.message);
        }
        if (current && !load.layers.empty()) {
            std::string names;
            for (const ui::LevelLayer& layer : load.layers)
                names += (names.empty() ? "" : ", ") + layer_title(layer.name);
            log(s, LogLevel::Info, "Shown with your map, to look at only: " + names + ". They are under Other levels in the Scene.");
        }
        session.adopt_layers(loader.request, std::move(load.layers));
    }
    if (!session.is_open() || !session.layer_request()) return;
    loader.request = *session.layer_request();
    const foundation::IdNamerSources names{ui::snapshot_id_names(session.document(), session.names()),
                                           ui::game_name_source(session.names_shared())};
    loader.pending = ui::app_async([names, corpus = session.corpus(), levels = session.names().roster_levels(),
                                                     level = loader.request.level, children = session.loaded_children()]() mutable {
        const foundation::ScopedIdNamer scope(names);
        return ui::load_layers(corpus, levels, level, std::move(children));
    });
}

void load_layers_behind_card(Shell& s) {
    // A load for the map that was open before may still run: it ends first, then this map's starts.
    run_behind_opening_card(finish_layer_loads);
    tick_layers(s);
    run_behind_opening_card(finish_layer_loads);
    tick_layers(s);
    run_behind_opening_card([&s] { sync_viewport_layers(s); });
}

void finish_layer_loads() {
    if (g_layer_loader.pending.valid()) g_layer_loader.pending.wait();
}

void sync_hidden(Shell& s) { tick_user_hidden(s); }

}  // namespace echo::shell

// The Scene part (UX.md sections 7 and 8): the map's folders, objects, lights and scripts in one list, with the eye, the
// lock, Show all and search. Its rows are built again only after an edit, a fold or a new search; a frame draws the
// rows in view.
#include "scene_part.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <imgui_internal.h>

#include <echo/persistence/minted_name.hpp>
#include <ui/inspect_setup.hpp>
#include <ui/light_defaults.hpp>
#include <ui/object_names.hpp>
#include <ui/prefabs.hpp>
#include <ui/scene_groups.hpp>
#include <ui/scene_rows.hpp>
#include <ui/script_instances.hpp>
#include <ui/shell_layout.hpp>
#include <ui/ux6_parts.hpp>
#include <ui/view_hide.hpp>
#include <ui/vis_zone_gizmos.hpp>

#include "command_hooks.hpp"
#include "commands.hpp"
#include "frame_hooks.hpp"
#include "collision_overlay_ui.hpp"
#include "hierarchy_state.hpp"
#include "library_panel.hpp"
#include "light_overlay.hpp"
#include "object_templates.hpp"
#include "panels.hpp"
#include "prefab_ui.hpp"
#include "scene_presets.hpp"
#include "scene_row_paint.hpp"
#include "tool_dock.hpp"
#include "ui_kit.hpp"
#include "user_hidden.hpp"
#include "viewport_tools.hpp"
#include "volumetric_light_ui.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

using persistence::is_minted_name;
using ui::SceneItem;
using ui::SceneItemType;
using ui::SceneKind;
using ui::SceneRow;
using scene_row::draw_count;
using scene_row::draw_name;
using scene_row::row_box;
using scene_row::RowBox;

constexpr const char* kDragPayload = "EMK2_SCENE_ROWS";   // carries nothing: the rows are in g_scene.dragged

// What a row stands for, still right after the rows are built again.
struct RowKey {
    SceneItemType type{};
    u64           id{};
    bool          operator==(const RowKey&) const = default;
};

struct Ids {
    std::vector<ActorId> actors;
    std::vector<LightId> lights;
    operator ObjectIds() const { return {actors, lights}; }
};

struct BuiltFor {
    u64         generation{~u64{0}};
    u64         shown{};
    u64         folders{};
    u64         content{};
    std::size_t scripts{};
    bool        operator==(const BuiltFor&) const = default;
};

struct SceneList {
    BuiltFor                 built;
    bool                     items_dirty{true};
    bool                     rows_dirty{true};
    // Per object, light and script, in that order; worked out again only when a name changed.
    std::vector<std::string> names;
    std::vector<std::string> engine_names;
    std::vector<std::string> script_names;   // per object: those of the scripts on it
    ui::NameOrder            order;
    std::vector<SceneItem>   items;
    std::vector<std::string> folders;
    ui::SceneRows            list;
    std::vector<SceneRow>&   rows{list.rows};
    ui::SceneFolds           folds;
    bool                     by_type{};   // every object under its kind, also those in folders
    std::string              search;
    u32                      hidden_kinds{};   // a bit per SceneKind the filter leaves out
    u64                      material{};       // the filter keeps only what draws it; 0 is any
    std::array<u32, ui::kSceneKindCount> kind_totals{};

    std::optional<RowKey> anchor;       // where a Shift range starts
    std::optional<RowKey> last_seen;    // the selection the list last scrolled to
    bool                  scroll_to_seen{};
    std::string           picked_folder;   // the folder row clicked last: F2 renames it
    std::string           picked_alike;    // or the row of alike ones clicked last
    std::string           scroll_to_folder;

    std::optional<RowKey> renaming;
    u32                   renaming_in{ui::kNoFolder};   // the folder of the row being renamed: an object can have several rows
    std::string           renaming_folder;
    std::string           rename_text;
    bool                  rename_focus{};

    std::string menu_folder;   // the folder whose right-click menu is open
    std::vector<std::string> menu_folders;   // those the picked objects are in, for the object menu's rows
    Ids         dragged;
    u32         dragged_from{ui::kNoFolder};
};
SceneList g_scene;

void report(Shell& s, std::span<const Diagnostic> problems) {
    for (const Diagnostic& d : problems) {
        if (d.severity != Severity::Info) message(s, d.message);
    }
}

SceneKind kind_of(const ui::OutlineEntry& object, u8 roles, bool from_game) {
    using ui::ActorKind;
    const ActorKind kind = object.kind;
    if (kind == ActorKind::Script) return SceneKind::Scripts;
    if (kind == ActorKind::UiPanel) return SceneKind::Screens;
    if (kind == ActorKind::Effect || ui::names_an_effect(object.asset_name)) return SceneKind::Effects;
    // Nothing to see: the markers, lists and cameras the game's rules and scripts look up.
    if (kind == ActorKind::Point || kind == ActorKind::List || kind == ActorKind::Camera) {
        return (roles & ui::kRoleSound) != 0 ? SceneKind::Sounds : (roles & ui::kRoleLight) != 0 ? SceneKind::Lights : SceneKind::Helpers;
    }
    // A trigger of the game's or of a kit belongs to their scripts; the user's own is part of what they build.
    if (kind == ActorKind::Event && from_game) return SceneKind::Helpers;
    // A shape of the user's stays with the props whatever players can do with it.
    const bool model = kind == ActorKind::StaticMesh || kind == ActorKind::Prop || kind == ActorKind::Model || kind == ActorKind::GrabPoint;
    if (!from_game && ((object.mesh_group != 0 && model) || kind == ActorKind::Platform)) return SceneKind::Props;
    if ((roles & ui::kRoleGameplay) != 0) return SceneKind::Gameplay;
    // A model that also makes a sound is listed as what you see.
    if ((roles & ui::kRoleSound) != 0 && object.mesh_group == 0) return SceneKind::Sounds;
    if ((roles & ui::kRoleLight) != 0) return SceneKind::Lights;
    switch (kind) {
        case ActorKind::Event:
        case ActorKind::Disc:
        case ActorKind::Team:
        case ActorKind::Gameplay: return SceneKind::Gameplay;
        default: return SceneKind::Props;
    }
}

// Objects drawing a material whose name has the search in it.
std::vector<bool> drawing_material(Shell& s, std::string_view search) {
    std::vector<bool> found;
    if (search.size() < 3) return found;
    std::vector<u64> materials;
    for (const ui::MaterialUse& use : ui::level_materials(s.controller)) {
        if (ui::text_has_words(scene_material_name(s, use.material), search)) materials.push_back(use.material);
    }
    if (materials.empty()) return found;
    found.resize(s.outline.size());
    for (u32 i = 0; i < found.size(); ++i) {
        found[i] = std::ranges::any_of(materials, [&](u64 m) { return ui::actor_uses_material(s.controller, i, m); });
    }
    return found;
}

RowKey key_of(Shell& s, const SceneItem& item) {
    if (item.type == SceneItemType::Script) return {item.type, list_scripts(s)[item.index].key};
    if (item.type == SceneItemType::Light) return {item.type, static_cast<u32>(s.session().document().lights[item.index].id)};
    return {item.type, static_cast<u32>(s.session().document().actors[item.index].id)};
}

// Its first row, or the one closest to row `beside`: an object has a row in each of its folders.
std::size_t row_of(Shell& s, const RowKey& key, std::size_t beside = 0) {
    std::size_t best = g_scene.rows.size();
    for (std::size_t i = 0; i < g_scene.rows.size(); ++i) {
        if (g_scene.rows[i].type != SceneRow::Type::Item || key_of(s, g_scene.items[g_scene.rows[i].value]) != key) continue;
        if (i >= beside) return best < g_scene.rows.size() && beside - best < i - beside ? best : i;
        best = i;
    }
    return best;
}

std::string engine_name_of(Shell& s, u32 object) {
    const ui::OutlineEntry& entry = s.outline[object];
    return entry.recovered ? ui::engine_name(s.session().document().actors[object], s.session().names()) : entry.game_name;
}

void rebuild_names(Shell& s, std::span<const ScriptRow> scripts) {
    const model::Document& doc = s.session().document();
    const std::size_t      count = doc.actors.size() + doc.lights.size() + scripts.size();
    bool                   changed = g_scene.names.size() != count;
    g_scene.names.resize(count);
    std::size_t at = 0;
    const auto  put = [&](std::string_view name) {
        std::string& kept = g_scene.names[at++];
        if (kept == name) return;
        kept = name;
        changed = true;
    };
    for (u32 i = 0; i < doc.actors.size(); ++i) put(s.outline[i].label);
    for (const model::SceneLight& light : doc.lights) put(ui::plain_light_name(light.name));
    for (const ScriptRow& script : scripts) put(script.name);
    if (!changed) return;
    g_scene.engine_names.assign(count, {});
    for (u32 i = 0; i < doc.actors.size(); ++i) g_scene.engine_names[i] = engine_name_of(s, i);
    g_scene.order = ui::order_names(g_scene.names);
}

void find_by_material(Shell& s) {
    const std::vector<bool> matches = drawing_material(s, g_scene.search);
    for (SceneItem& item : g_scene.items) item.found = item.type == SceneItemType::Object && item.index < matches.size() && matches[item.index];
}

bool filtered() { return g_scene.hidden_kinds != 0 || g_scene.material != 0; }

void leave_out(Shell& s) {
    for (SceneItem& item : g_scene.items) {
        item.left_out = (g_scene.hidden_kinds >> static_cast<u32>(item.kind) & 1u) != 0
                        || (g_scene.material != 0 && (item.type != SceneItemType::Object || !ui::actor_uses_material(s.controller, item.index, g_scene.material)));
    }
}

template <class Key>
struct FolderList {
    std::vector<std::pair<Key, u32>> pairs;
    void add(Key key, u32 folder) { pairs.emplace_back(key, folder); }
    void sort() { std::ranges::sort(pairs); }
    auto of(Key key) const { return std::ranges::equal_range(pairs, key, {}, &std::pair<Key, u32>::first); }
};

void rebuild_items(Shell& s) {
    const model::Document& doc = s.session().document();
    const std::span<const u8> roles = ui::scene_roles(s.controller);
    g_scene.items.clear();
    g_scene.folders.clear();
    FolderList<u64>     folders_of_node;
    FolderList<LightId> folders_of_light;
    const std::span<const ui::SetView> views = ui::scene_sets(s.controller);
    const auto&                        sets = ui::scene_data(s.controller).sets;
    for (std::size_t i = 0; i < sets.size() && !g_scene.by_type; ++i) {
        const bool lights = std::ranges::any_of(sets[i].lights, [&](LightId id) { return std::ranges::find(doc.lights, id, &model::SceneLight::id) != doc.lights.end(); });
        // Its last object was deleted: the folder goes too, and an undo brings back both.
        if (views[i].members == 0 && !lights && !(sets[i].members.empty() && sets[i].lights.empty())) continue;
        const u32 folder = static_cast<u32>(g_scene.folders.size());
        g_scene.folders.push_back(sets[i].name);
        for (u64 nodeid : sets[i].members) folders_of_node.add(nodeid, folder);
        for (LightId id : sets[i].lights) folders_of_light.add(id, folder);
    }
    folders_of_node.sort();
    folders_of_light.sort();
    // The last item gets a row in each of its folders.
    const auto put_in_folders = [](const auto& folders) {
        bool first = true;
        for (const auto& in : folders) {
            if (!first) g_scene.items.push_back(SceneItem(g_scene.items.back()));
            g_scene.items.back().folder = in.second;
            first = false;
        }
    };
    g_scene.kind_totals = {};
    const std::span<const ScriptRow> scripts = list_scripts(s);
    rebuild_names(s, scripts);
    g_scene.script_names.assign(doc.actors.size(), {});
    for (const ScriptRow& script : scripts) {
        if (!script.runs_on) continue;
        const auto on = std::ranges::find(doc.actors, *script.runs_on, &model::Actor::id);
        if (on == doc.actors.end()) continue;
        std::string& names = g_scene.script_names[static_cast<std::size_t>(on - doc.actors.begin())];
        names += (names.empty() ? "" : ", ") + script.name;
    }
    const u32 objects = static_cast<u32>(doc.actors.size()), lights = static_cast<u32>(doc.lights.size());
    const ui::BakeHelpers helpers(s.session().derived_light_tags());
    g_scene.items.reserve(g_scene.names.size());
    for (const u32 at : g_scene.order.order) {
        SceneItem& item = g_scene.items.emplace_back(SceneItem{.name = g_scene.names[at], .also = g_scene.engine_names[at], .alike = g_scene.order.alike[at]});
        if (at < objects) {
            item.index = at;
            item.scripts = g_scene.script_names[at];
            item.kind = kind_of(s.outline[at], at < roles.size() ? roles[at] : u8{0}, doc.actors[at].name.empty() || is_minted_name(doc.actors[at].name));
            ++g_scene.kind_totals[static_cast<std::size_t>(item.kind)];
            put_in_folders(folders_of_node.of(static_cast<u64>(doc.actors[at].nodeid)));
        } else if (at < objects + lights) {
            item.type = SceneItemType::Light;
            item.index = at - objects;
            item.kind = helpers.contains(doc.lights[item.index]) ? SceneKind::BakeHelpers : SceneKind::Lights;
            ++g_scene.kind_totals[static_cast<std::size_t>(item.kind)];
            put_in_folders(folders_of_light.of(doc.lights[item.index].id));
        } else {
            item.type = SceneItemType::Script;
            item.index = at - objects - lights;
            item.kind = SceneKind::Scripts;
            ++g_scene.kind_totals[static_cast<std::size_t>(item.kind)];
        }
    }
    find_by_material(s);
    leave_out(s);
}

std::optional<RowKey> selected_key(const Shell& s) {
    const ui::Selection& selection = s.controller.selection();
    if (!selection.actors().empty()) return RowKey{SceneItemType::Object, static_cast<u32>(selection.actors().back())};
    if (!selection.lights().empty()) return RowKey{SceneItemType::Light, static_cast<u32>(selection.lights().back())};
    return std::nullopt;
}

void set_open(std::unordered_set<std::string>& open_ones, std::string name, bool open) {
    if (open) open_ones.insert(std::move(name));
    else open_ones.erase(name);
    g_scene.rows_dirty = true;
}

void set_fold(const SceneRow& row, bool open) {
    if (row.type == SceneRow::Type::Folder) set_open(g_scene.folds.folders, g_scene.folders[row.value], open);
    else if (row.type == SceneRow::Type::Alike) set_open(g_scene.folds.alike, ui::alike_key(g_scene.items[row.value], g_scene.folders), open);
    else g_scene.folds.kinds[row.value] = open;
    g_scene.rows_dirty = true;
}

// Opens the group `key` is in, so its row can be shown.
void open_group_of(Shell& s, const RowKey& key) {
    for (const SceneItem& item : g_scene.items) {
        if (key_of(s, item) != key) continue;
        const bool filed = item.folder != ui::kNoFolder;
        set_fold({filed ? SceneRow::Type::Folder : SceneRow::Type::Kind, filed ? item.folder : static_cast<u32>(item.kind)}, true);
        set_open(g_scene.folds.alike, ui::alike_key(item, g_scene.folders), true);
        return;
    }
}

// "kiosk" for Screens, from the search box's own list of words.
const std::array<std::string, ui::kSceneKindCount>& kind_words() {
    static const std::array<std::string, ui::kSceneKindCount> kWords = [] {
        std::array<std::string, ui::kSceneKindCount> words;
        for (std::size_t kind = 0; kind < words.size(); ++kind) words[kind] = other_search_words(ui::kSceneKindNames[kind]);
        return words;
    }();
    return kWords;
}

void update_rows(Shell& s) {
    const BuiltFor now{s.controller.document_generation(), s.content_revision + ui::naming_generation(), ui::folders_revision(s.controller), s.controller.content_revision(),
                       list_scripts(s).size()};
    if (now.generation != g_scene.built.generation) {
        g_scene.folds = {};
        g_scene.search.clear();
        g_scene.material = 0;
        g_scene.renaming.reset();
        g_scene.renaming_folder.clear();
        g_scene.picked_folder.clear();
        g_scene.picked_alike.clear();
        g_scene.anchor.reset();
        for (const std::string& note : ui::take_folder_notes(s.controller)) log(s, LogLevel::Info, note);
    }
    if (now != g_scene.built) g_scene.items_dirty = true;
    g_scene.built = now;
    if (g_scene.items_dirty) rebuild_items(s);
    // Something selected elsewhere: its group opens and the list scrolls to it.
    if (const std::optional<RowKey> selected = selected_key(s); selected != g_scene.last_seen) {
        g_scene.last_seen = selected;
        g_scene.scroll_to_seen = selected.has_value();
        const bool stale = g_scene.items_dirty || g_scene.rows_dirty;
        if (selected && (stale || row_of(s, *selected) == g_scene.rows.size())) open_group_of(s, *selected);
    }
    if (g_scene.items_dirty || g_scene.rows_dirty) {
        ui::build_scene_rows(g_scene.items, g_scene.folders, g_scene.folds, g_scene.search, g_scene.list, kind_words());
    }
    g_scene.items_dirty = g_scene.rows_dirty = false;
}

void add_item(Shell& s, const SceneItem& item, Ids& ids) {
    const model::Document& doc = s.session().document();
    if (item.type == SceneItemType::Object) ids.actors.push_back(doc.actors[item.index].id);
    else if (item.type == SceneItemType::Light) ids.lights.push_back(doc.lights[item.index].id);
}

Ids selection_ids(const Shell& s) {
    const ui::Selection& selection = s.controller.selection();
    return {{selection.actors().begin(), selection.actors().end()}, {selection.lights().begin(), selection.lights().end()}};
}

Ids folder_ids(Shell& s, std::string_view folder) {
    Ids         ids{ui::set_members(s.controller, folder), {}};
    const auto& sets = ui::scene_data(s.controller).sets;
    const auto  set = std::ranges::find(sets, folder, &ui::SceneSet::name);
    if (set == sets.end()) return ids;
    const auto& lights = s.session().document().lights;
    for (LightId id : set->lights) {
        if (std::ranges::find(lights, id, &model::SceneLight::id) != lights.end()) ids.lights.push_back(id);
    }
    return ids;
}

bool is_selected(const Shell& s, const RowKey& key) {
    const ui::Selection& selection = s.controller.selection();
    if (key.type == SceneItemType::Object) return selection.contains(static_cast<ActorId>(key.id));
    return key.type == SceneItemType::Light && selection.contains_light(static_cast<LightId>(key.id));
}

// The row alone, or the whole selection when the row is part of it.
Ids acted_on(Shell& s, const SceneItem& item) {
    if (is_selected(s, key_of(s, item))) return selection_ids(s);
    Ids ids;
    add_item(s, item, ids);
    return ids;
}

void hide(Shell& s, const Ids& ids, bool hidden) {
    ui::set_objects_hidden(s.controller, ids.actors, ids.lights, hidden);
}

void lock(Shell& s, const Ids& ids, bool locked) {
    ui::set_objects_locked(s.controller, ids.actors, ids.lights, locked);
}

// A range over two folders passes an object in both twice.
template <class Id>
void drop_repeats(std::vector<Id>& ids) {
    std::unordered_set<Id> seen;
    std::erase_if(ids, [&](Id id) { return !seen.insert(id).second; });
}

void click_item(Shell& s, std::size_t row, bool shift, bool ctrl) {
    const SceneItem& item = g_scene.items[g_scene.rows[row].value];
    const RowKey     key = key_of(s, item);
    if (item.type == SceneItemType::Script) {
        open_workspace(s, "script", key.id);
        return;
    }
    if (item.type == SceneItemType::Object && ui::inspect::picking()) {
        ui::inspect::deliver_pick(static_cast<ActorId>(key.id));
        return;
    }
    g_scene.picked_folder.clear();
    g_scene.picked_alike.clear();
    Ids ids;
    if (shift && g_scene.anchor) {
        for (u32 i : ui::scene_range(g_scene.rows, row_of(s, *g_scene.anchor, row), row)) add_item(s, g_scene.items[i], ids);
        drop_repeats(ids.actors);
        drop_repeats(ids.lights);
        if (!ids.actors.empty() || !ids.lights.empty()) {
            s.controller.select_box(ids.actors, ids.lights, ctrl ? ui::SelectMode::Add : ui::SelectMode::Replace);
            g_scene.last_seen = selected_key(s);
            return;
        }
    }
    g_scene.anchor = key;
    add_item(s, item, ids);
    const ui::SelectMode mode = !ctrl ? ui::SelectMode::Replace : is_selected(s, key) ? ui::SelectMode::Remove : ui::SelectMode::Add;
    s.controller.select_box(ids.actors, ids.lights, mode);
    g_scene.last_seen = selected_key(s);   // chosen here, so the list must not jump
}

void click_folder(Shell& s, const std::string& folder, bool ctrl) {
    const Ids ids = folder_ids(s, folder);
    s.controller.select_box(ids.actors, ids.lights, ctrl ? ui::SelectMode::Add : ui::SelectMode::Replace);
    g_scene.picked_folder = folder;
    g_scene.picked_alike.clear();
    g_scene.last_seen = selected_key(s);
}

// Selects every object of a row of alike ones, as a folder's row does.
void click_alike(Shell& s, const SceneRow& row, bool ctrl) {
    Ids ids;
    for (u32 i = 0; i < row.count; ++i) add_item(s, g_scene.items[g_scene.list.shown[row.first + i]], ids);
    s.controller.select_box(ids.actors, ids.lights, ctrl ? ui::SelectMode::Add : ui::SelectMode::Replace);
    g_scene.picked_folder.clear();
    g_scene.picked_alike = ui::alike_key(g_scene.items[row.value], g_scene.folders);
    g_scene.last_seen = selected_key(s);
}

void rename_folder_row(const std::string& folder) {
    g_scene.renaming.reset();
    g_scene.renaming_folder = folder;
    g_scene.rename_text = folder;
    g_scene.rename_focus = true;
}

void rename_item_row(Shell& s, const SceneItem& item) {
    if (item.type == SceneItemType::Script) return;
    const model::Document& doc = s.session().document();
    if (item.type == SceneItemType::Object && is_locked(s, doc.actors[item.index].id)) return;
    g_scene.renaming_folder.clear();
    g_scene.renaming = key_of(s, item);
    g_scene.renaming_in = item.folder;
    g_scene.rename_text = item.type == SceneItemType::Light ? ui::plain_light_name(doc.lights[item.index].name) : s.outline[item.index].label;
    g_scene.rename_focus = true;
}

// The name box in place of a row. `apply` returns why the name was turned down, or "".
template <class Apply>
void draw_rename(Apply apply) {
    if (g_scene.rename_focus) ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(-px(6));
    const bool typed = text_field(kit::label("##rename"), g_scene.rename_text);
    const bool left = !g_scene.rename_focus && !ImGui::IsItemActive();
    g_scene.rename_focus = false;
    if (typed) {
        const std::string why = apply(g_scene.rename_text);
        if (!why.empty()) {
            refuse_field(why);
            g_scene.rename_focus = true;
            return;
        }
    }
    if (typed || left) {
        g_scene.renaming.reset();
        g_scene.renaming_folder.clear();
    }
}

std::string first_refusal(const Status& status) { return status.ok() || status.diagnostics().empty() ? std::string() : status.diagnostics().front().message; }

void remove_folder(Shell& s, const std::string& folder) { report(s, ui::remove_set(s.controller, folder).diagnostics()); }

void folder_entries(std::vector<MenuEntry>& out) {
    out.push_back({ICON_LC_MOUSE_POINTER_CLICK, "Select everything in it", [](Shell& s) { select_folder(s, g_scene.menu_folder); }});
    out.push_back({ICON_LC_PENCIL, "Rename", [](Shell&) { rename_folder_row(g_scene.menu_folder); }, nullptr, nullptr, "F2"});
    out.push_back({});
    out.push_back({ICON_LC_FOLDER_X, "Remove the folder, keep the objects", [](Shell& s) { remove_folder(s, g_scene.menu_folder); }});
    out.push_back({ICON_LC_TRASH_2, "Delete the folder and its objects", [](Shell& s) {
                       select_folder(s, g_scene.menu_folder);
                       if (s.controller.selection().actors().empty() && s.controller.selection().lights().empty()) remove_folder(s, g_scene.menu_folder);
                       else run_command(s, Command::Delete);
                   }});
}

// In kSetColours order; grey is how a folder looks without a colour.
ImU32 folder_colour(u8 colour) {
    static constexpr std::array<ImU32, ui::kSetColours.size() - 1> kShown{IM_COL32(0xF0, 0x6A, 0x6A, 0xFF), IM_COL32(0xF2, 0x9A, 0x4B, 0xFF),
                                                                          IM_COL32(0xE8, 0xCB, 0x55, 0xFF), IM_COL32(0x72, 0xC9, 0x7A, 0xFF),
                                                                          IM_COL32(0x4F, 0xC4, 0xBC, 0xFF), IM_COL32(0x6A, 0x9D, 0xF2, 0xFF),
                                                                          IM_COL32(0xB1, 0x86, 0xEE, 0xFF)};
    return colour < kShown.size() ? kShown[colour] : tok::text_dim;
}

// The last line of a folder's menu: one dot per colour.
void draw_folder_colours(Shell& s, const std::string& folder, u8 now) {
    const float  size = px(22);
    const ImVec2 line = ImGui::GetCursorScreenPos();
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    draw->AddLine(ImVec2(line.x + px(4), line.y + px(3)), ImVec2(line.x + ImGui::GetContentRegionAvail().x - px(4), line.y + px(3)), tok::border_open);
    ImGui::SetCursorScreenPos(ImVec2(line.x + px(5), line.y + px(8)));
    for (u8 colour = 0; colour < ui::kSetColours.size(); ++colour) {
        if (colour != 0) ImGui::SameLine(0.f, px(2));
        ImGui::PushID(colour);
        const bool   pressed = ImGui::InvisibleButton("##folder_colour", ImVec2(size, size));
        const ImVec2 at = ImGui::GetItemRectMin();
        const ImVec2 middle(at.x + size * 0.5f, at.y + size * 0.5f);
        draw->AddCircleFilled(middle, px(6), folder_colour(colour));
        if (colour == now || ImGui::IsItemHovered()) draw->AddCircle(middle, px(9), colour == now ? tok::accent : tok::text_2, 0, px(1.5f));
        if (ImGui::IsItemHovered()) kit::SetTooltip(kit::format("%s", colour == ui::kPlainSetColour ? "No colour" : ui::kSetColours[colour].data()));
        ImGui::PopID();
        if (!pressed) continue;
        report(s, ui::set_set_colour(s.controller, folder, colour).diagnostics());
        ImGui::CloseCurrentPopup();
    }
}

// "Make this object a...": the ready-made behaviours, and for one object the kinds of stock object.
constexpr u64 kKindRow = u64{1} << 32;
constexpr u64 kPathRow = u64{1} << 33;

void ask_make_into(Shell& s) {
    const std::vector<ActorId> targets = selection_ids(s).actors;
    if (std::ranges::any_of(targets, [&](ActorId id) { return is_locked(s, id); })) return message(s, "What you picked is locked. Unlock it first.");
    ChooseSpec                 spec;
    spec.title = targets.size() == 1 ? "Make this object a..." : "Make these objects...";
    spec.empty = "Nothing here fits what is selected.";
    if (const ui::PrefabLibrary* const library = ui::prefabs_for(s.controller, nullptr)) {
        for (const MakeIntoRow& row : make_into_rows(s.controller, targets)) {
            if (row.refusal != ui::PrefabRefusal::None) continue;
            const ui::Prefab& prefab = library->prefabs[row.prefab];
            spec.rows.push_back({row.prefab, prefab.title, prefab.sentence, ICON_LC_SPARKLES});
        }
    }
    if (targets.size() == 1) {
        spec.rows.push_back({kPathRow, "Object that moves along a path", "It visits points you place, back and forth or round in a loop.", ICON_LC_ROUTE});
        refresh_stock_census(s);
        const model::Actor* const         actor = model::find_actor(s.session().document(), targets[0]);
        const std::span<const ObjectKind> kinds = object_kinds();
        for (std::size_t i = 0; i < kinds.size() && actor != nullptr; ++i) {
            if (kinds[i].curated && kind_refusals(*actor, kinds[i].system).ok()) spec.rows.push_back({kKindRow | i, kinds[i].name, kinds[i].description, ICON_LC_FLAG});
        }
    }
    spec.on_pick = [targets](Shell& shell, u64 key) {
        if (key == kPathRow) {
            make_path(shell, targets[0]);
        } else if ((key & kKindRow) != 0) {
            const std::size_t kind = static_cast<std::size_t>(key & ~kKindRow);
            if (kind < object_kinds().size()) report(shell, make_object_a(shell, targets[0], object_kinds()[kind].system).diagnostics());
        } else if (const ui::PrefabLibrary* const library = ui::prefabs_for(shell.controller, nullptr); library != nullptr && key < library->prefabs.size()) {
            (void)make_into(shell, library->prefabs[static_cast<std::size_t>(key)], targets);
        }
    };
    choose(s, std::move(spec));
}

const char* needs_object(const Shell& s) { return s.controller.selection().actors().empty() ? "Click an object in the map first" : ""; }

// The eye and the lock at the row's right end.
struct RowMarks {
    bool eye{}, lock{};   // pressed
};
RowMarks draw_marks(const RowBox& box, bool selected, bool hidden, bool locked, bool light) {
    RowMarks pressed;
    if (box.hovered || selected || hidden) {
        pressed.eye = scene_row::draw_mark(box, 0, "##eye", hidden ? ICON_LC_EYE_OFF : ICON_LC_EYE, light ? "scene_part.eye_light" : "scene_part.eye", hidden);
    }
    if (box.hovered || locked) {
        pressed.lock = scene_row::draw_mark(box, 1, "##lock", locked ? ICON_LC_LOCK : ICON_LC_LOCK_OPEN, "scene_part.lock", locked);
    }
    return pressed;
}

// The place under the mouse says itself what letting go does.
constexpr ImGuiDragDropFlags kShowOwnHint = ImGuiDragDropFlags_AcceptBeforeDelivery | ImGuiDragDropFlags_AcceptNoPreviewTooltip;

// Rows dropped anywhere in a group go into that folder, or out of theirs over a kind.
void accept_rows(Shell& s, u32 folder) {
    if (g_scene.by_type || !ImGui::BeginDragDropTarget()) return;
    if (const ImGuiPayload* const payload = ImGui::AcceptDragDropPayload(kDragPayload, kShowOwnHint)) {
        const std::string into = folder < g_scene.folders.size() ? g_scene.folders[folder] : std::string();
        const Ids&        ids = g_scene.dragged;
        const bool        dropped = payload->IsDelivery();
        ImGui::EndDragDropTarget();   // inside it the hint would be see-through
        if (folder == g_scene.dragged_from) kit::SetTooltip("It stays where it is");
        else if (into.empty()) kit::SetTooltip("Let go to take it out of its folder");
        else if (ImGui::GetIO().KeyCtrl) kit::SetTooltip(kit::format("Let go to put it in the folder %s too", into.c_str()));
        else kit::SetTooltip(kit::format("Let go to put it in the folder %s", into.c_str()));
        if (!dropped) return;
        // Dropped where it came from, nothing happens: a move would only take it out of its other folders.
        if (!into.empty() && ImGui::GetIO().KeyCtrl) report(s, ui::add_to_folder(s.controller, into, ids.actors, ids.lights).diagnostics());
        else if (folder != g_scene.dragged_from) report(s, ui::move_to_folder(s.controller, into, ids.actors, ids.lights).diagnostics());
        if (!into.empty()) g_scene.folds.folders.insert(into);
        return;
    }
    ImGui::EndDragDropTarget();
}

// `parent` is one of the dragged objects, or moves with one already.
bool would_loop(Shell& s, ActorId parent) {
    for (std::optional<ActorId> up = parent; up;) {
        if (std::ranges::find(g_scene.dragged.actors, *up) != g_scene.dragged.actors.end()) return true;
        const model::Actor* const actor = model::find_actor(s.session().document(), *up);
        up = actor != nullptr ? actor->parent : std::nullopt;
    }
    return false;
}

constexpr const char* kFollowStep = "Move with another object";

void undo_follow(Shell& s) {
    if (s.controller.undo_label() == kFollowStep) run_command(s, Command::Undo);
    else message(s, "This isn't the last change any more. Ctrl+Z takes changes back one by one.");
}

void follow(Shell& s, ActorId parent, const std::string& name) {
    const Ids  ids = g_scene.dragged;
    const bool locked = std::ranges::any_of(ids.actors, [&](ActorId id) { return is_locked(s, id); })
                        || std::ranges::any_of(ids.lights, [&](LightId id) { return is_locked(s, id); });
    if (locked) return message(s, "What you dragged is locked. Unlock it first.");
    const u64 before = s.controller.edit_revision();
    {
        ui::BatchScope step(s.controller, kFollowStep, false);
        Status         done;
        if (!ids.actors.empty()) done = s.controller.reparent(ids.actors, parent);
        for (std::size_t i = 0; i < ids.lights.size() && done.ok(); ++i) done = s.controller.attach_light(ids.lights[i], parent);
        if (!done.ok()) return report(s, done.diagnostics());
        step.commit();
    }
    if (s.controller.edit_revision() == before) return;
    const std::size_t count = ids.actors.size() + ids.lights.size();
    message(s, (count == 1 ? "It moves with " : std::to_string(count) + " objects move with ") + name + " now.", "Undo", undo_follow);
}

// Rows dropped on an object move with it from then on.
void accept_followers(Shell& s, ActorId parent, std::string_view name) {
    if (ImGui::BeginDragDropTarget()) {
        if (accept_look_tile(s, parent, std::string(name))) return;
        ImGui::EndDragDropTarget();
    }
    if (std::ranges::find(g_scene.dragged.actors, parent) != g_scene.dragged.actors.end() || !ImGui::BeginDragDropTarget()) return;
    if (const ImGuiPayload* const payload = ImGui::AcceptDragDropPayload(kDragPayload, kShowOwnHint)) {
        const std::string onto(name);
        const bool        loop = would_loop(s, parent), dropped = payload->IsDelivery();
        ImGui::EndDragDropTarget();
        if (loop) kit::SetTooltip(kit::format("%s already moves with what you drag", onto.c_str()));
        else kit::SetTooltip(kit::format("Let go to make it move with %s", onto.c_str()));
        if (dropped && !loop) follow(s, parent, onto);
        return;
    }
    ImGui::EndDragDropTarget();
}

// The arrow keys (not Tab) moved the focus onto the last item.
std::optional<ImGuiKeyChord> arrow_landed() {
    const ImGuiContext& g = *GImGui;
    if (g.NavJustMovedToId == 0 || g.NavJustMovedToId != ImGui::GetItemID() || g.NavJustMovedToIsTabbing) return std::nullopt;
    return g.NavJustMovedToKeyMods;
}

// The map changed while its rows were being drawn; they are built again next frame.
bool edited(const Shell& s) { return s.controller.content_revision() != g_scene.built.content; }

// What a search found a row by; empty when the list shows it anyway.
std::string found_by(const SceneRow& row) {
    const SceneItem& item = g_scene.items[row.value];
    if (g_scene.search.empty()) return {};
    switch (row.why) {
        case ui::SceneMatch::Name:
        case ui::SceneMatch::Group:    return {};
        case ui::SceneMatch::Kind:     return item.folder == ui::kNoFolder ? "" : ui::kSceneKindNames[static_cast<std::size_t>(item.kind)];   // else the header says it
        case ui::SceneMatch::GameName: return "game's name: " + std::string(item.also);
        case ui::SceneMatch::Script:   return "script: " + std::string(item.scripts);
        case ui::SceneMatch::Material: return "its material";
    }
    return {};
}

// Dimmed behind the name, in what room is left.
void draw_found_by(const RowBox& box, const SceneRow& row, ImVec2 name_at, float right, std::string_view name) {
    const std::string why = found_by(row);
    const ImVec2      at(name_at.x + ImGui::CalcTextSize(name.data(), name.data() + name.size()).x + px(10), name_at.y);
    if (why.empty() || at.x + px(24) > right) return;
    draw_name(at, right, kit::text(why.c_str()).c_str(), tok::text_disabled, false);
    if (box.hovered && ImGui::IsMouseHoveringRect(ImVec2(at.x, box.min.y), ImVec2(right, box.max.y))) kit::SetTooltip(kit::format("Found by %s", why.c_str()));
}

// "Blue diamond  51": the arrow opens it, a click on the name selects them all.
void draw_alike_row(Shell& s, const SceneRow& row, float height) {
    const SceneItem&  item = g_scene.items[row.value];
    const std::string key = ui::alike_key(item, g_scene.folders);
    const std::string name(ui::numbered_name(item.name).base);
    ImGui::PushID("alike");
    ImGui::PushID(key.c_str());
    const RowBox box = row_box(g_scene.picked_alike == key, height);
    const bool   selects = item.type != SceneItemType::Script && ImGui::GetIO().MousePos.x >= box.min.x + px(42);
    if (box.pressed && selects) click_alike(s, row, ImGui::GetIO().KeyCtrl);
    else if (box.pressed) set_fold(row, !row.open);
    if (item.type != SceneItemType::Script && ImGui::BeginPopupContextItem("##alike_menu")) {
        static std::vector<MenuEntry> entries;
        if (ImGui::IsWindowAppearing()) {
            click_alike(s, row, false);
            entries.clear();
            object_menu_entries(s, entries);
        }
        draw_menu_entries(s, entries);
        ImGui::EndPopup();
    }
    if (!edited(s)) {
        const float text_y = box.min.y + (height - ImGui::GetTextLineHeight()) * 0.5f;
        kit::AddText(ImGui::GetWindowDrawList(), ImVec2(box.min.x + px(24), text_y), tok::text_dim, row.open ? ICON_LC_CHEVRON_DOWN : ICON_LC_CHEVRON_RIGHT);
        const ImVec2 name_at(box.min.x + px(42), text_y);
        const float  right = draw_count(box, text_y, 0.f, row.count);
        draw_name(name_at, right, kit::text(name.c_str()).c_str(), tok::text, false);
        draw_found_by(box, row, name_at, right, name);
    }
    ImGui::PopID();
    ImGui::PopID();
}

void draw_header_row(Shell& s, const SceneRow& row, float height) {
    const bool        is_folder = row.type == SceneRow::Type::Folder;
    const std::string name = is_folder ? g_scene.folders[row.value] : std::string(ui::kSceneKindNames[row.value]);
    ImGui::PushID(is_folder ? "folder" : "kind");
    ImGui::PushID(is_folder ? name.c_str() : ui::kSceneKindNames[row.value]);
    if (is_folder && g_scene.renaming_folder == name) {
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + px(22));
        draw_rename([&](const std::string& to) {
            const std::string why = first_refusal(ui::rename_set(s.controller, name, to));
            if (why.empty()) {
                if (row.open) g_scene.folds.folders.insert(to);
                g_scene.picked_folder = to;
            }
            return why;
        });
        ImGui::PopID();
        ImGui::PopID();
        return;
    }
    const ui::SetView* view = nullptr;
    if (is_folder) {
        const std::span<const ui::SetView> views = ui::scene_sets(s.controller);
        const auto                         found = std::ranges::find(views, name, &ui::SetView::name);
        if (found != views.end()) view = &*found;
    }
    const u8     colour = view != nullptr ? view->colour : ui::kPlainSetColour;
    const bool   picked = is_folder && g_scene.picked_folder == name;
    const RowBox box = row_box(picked, height);
    const bool   on_arrow = ImGui::GetIO().MousePos.x < box.min.x + px(24);
    if (box.pressed && (!is_folder || on_arrow)) set_fold(row, !row.open);
    else if (box.pressed) click_folder(s, name, ImGui::GetIO().KeyCtrl);
    if (is_folder && !on_arrow && ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) rename_folder_row(name);
    if (is_folder && ImGui::BeginPopupContextItem("##folder_menu")) {
        static std::vector<MenuEntry> entries;
        g_scene.menu_folder = name;
        entries.clear();
        folder_entries(entries);
        draw_menu_entries(s, entries);
        draw_folder_colours(s, name, colour);
        ImGui::EndPopup();
    }
    accept_rows(s, is_folder ? row.value : ui::kNoFolder);

    const bool   hidden = view != nullptr && !view->shown;
    const float  text_y = box.min.y + (height - ImGui::GetTextLineHeight()) * 0.5f;
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    kit::AddText(draw, ImVec2(box.min.x + px(6), text_y), tok::text_dim, row.open ? ICON_LC_CHEVRON_DOWN : ICON_LC_CHEVRON_RIGHT);
    float left = box.min.x + px(26);
    if (is_folder) {
        kit::AddText(draw, ImVec2(left, text_y), folder_colour(colour), row.open ? ICON_LC_FOLDER_OPEN : ICON_LC_FOLDER);
        left += px(22);
    }
    const bool  locked = view != nullptr && view->locked;
    const float marks_width = !is_folder ? 0.f : box.hovered || locked ? ImGui::GetFrameHeight() * 2.f : picked || hidden ? ImGui::GetFrameHeight() : 0.f;
    draw_name(ImVec2(left, text_y), draw_count(box, text_y, marks_width, row.count), kit::text(name.c_str()).c_str(), hidden ? tok::text_disabled : tok::text,
              hidden);
    if (is_folder) {
        const RowMarks marks = draw_marks(box, picked, hidden, locked, false);
        if (marks.eye) (void)ui::show_set(s.controller, name, hidden);
        if (marks.lock) (void)ui::lock_set(s.controller, name, !locked);
    }
    ImGui::PopID();
    ImGui::PopID();
}

// Without finished lighting, or with another version's, every row would carry the mark.
bool lighting_marks_help(const Shell& s) {
    if (!s.bake || !s.bake->status().checked) return false;
    const ui::BakeStatus& status = s.bake->status();
    const bool            never = (status.custom_map || status.blank_map || status.stale.never_baked) && s.bake->bound().lighting == nullptr;
    return !never && !status.stale.baker_changed;
}

void draw_item_row(Shell& s, std::size_t row, float height) {
    const model::Document& doc = s.session().document();
    const SceneItem        item = g_scene.items[g_scene.rows[row].value];
    const RowKey           key = key_of(s, item);
    ImGui::PushID(static_cast<int>(item.type));
    ImGui::PushID(static_cast<int>(item.folder));
    ImGui::PushID(static_cast<int>(key.id ^ (key.id >> 32)));
    const auto done = [] {
        for (int i = 0; i < 3; ++i) ImGui::PopID();
    };
    if (g_scene.renaming == key && g_scene.renaming_in == item.folder) {
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + px(28));
        draw_rename([&](const std::string& to) {
            return first_refusal(item.type == SceneItemType::Light ? s.controller.rename_light(static_cast<LightId>(key.id), to)
                                                                   : s.controller.rename_actor(static_cast<ActorId>(key.id), to));
        });
        done();
        return;
    }
    const bool   selected = is_selected(s, key);
    const RowBox box = row_box(selected, height);
    const ImGuiIO& io = ImGui::GetIO();
    if (box.pressed) {
        click_item(s, row, io.KeyShift, io.KeyCtrl);
    } else if (const std::optional<ImGuiKeyChord> mods = arrow_landed();
               mods && (*mods & ImGuiMod_Ctrl) == 0 && item.type != SceneItemType::Script && !ui::inspect::picking()) {
        click_item(s, row, (*mods & ImGuiMod_Shift) != 0, false);
    }
    const bool script = item.type == SceneItemType::Script;
    if (!script) {
        if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) rename_item_row(s, item);
        if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_None)) {
            if (ImGui::GetDragDropPayload() == nullptr || !ImGui::GetDragDropPayload()->IsDataType(kDragPayload)) {
                g_scene.dragged = acted_on(s, item);
                g_scene.dragged_from = item.folder;
            }
            ImGui::SetDragDropPayload(kDragPayload, nullptr, 0);
            const std::size_t count = g_scene.dragged.actors.size() + g_scene.dragged.lights.size();
            kit::Text(kit::format(count == 1 ? "%zu object" : "%zu objects", count));
            kit::TextDisabled("On an object: it moves with that object");
            if (!g_scene.folders.empty()) kit::TextDisabled("On a folder: it goes in. Hold Ctrl to keep it in its old folder too");
            ImGui::EndDragDropSource();
        }
        if (item.type == SceneItemType::Object) accept_followers(s, static_cast<ActorId>(key.id), item.name);
        else accept_rows(s, item.folder);
        if (ImGui::BeginPopupContextItem("##object_menu")) {
            static std::vector<MenuEntry> entries;
            if (ImGui::IsWindowAppearing()) {
                if (!selected) click_item(s, row, false, false);
                entries.clear();
                object_menu_entries(s, entries);
            }
            draw_menu_entries(s, entries);
            ImGui::EndPopup();
        }
    }

    if (edited(s)) {   // by the drop or the menu: the row may be gone
        done();
        return;
    }

    const char*       icon = ICON_LC_FILE_CODE;
    const std::string name(item.name);
    bool        hidden = false, locked = false, marked = false;
    if (item.type == SceneItemType::Object) {
        const ActorId id = static_cast<ActorId>(key.id);
        icon = item.kind == SceneKind::Effects ? ICON_LC_SPARKLES : scene_row_icon(s, item.index);
        hidden = is_hidden(s, id) || actor_hidden(s, id);
        locked = is_locked(s, id);
        marked = has_blocking_need(s, id);
    } else if (item.type == SceneItemType::Light) {
        icon = light_row_icon(doc.lights[item.index]);
        hidden = is_hidden(s, static_cast<LightId>(key.id));
        locked = is_locked(s, static_cast<LightId>(key.id));
    }
    const float text_y = box.min.y + (height - ImGui::GetTextLineHeight()) * 0.5f;
    const float left = box.min.x + px(g_scene.rows[row].inner ? 44.f : 26.f);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    kit::AddText(draw, ImVec2(left, text_y), hidden ? tok::text_disabled : tok::text_dim, kit::text(icon));
    const float button = ImGui::GetFrameHeight();
    const bool  eye_shown = box.hovered || selected || hidden;
    const bool  lock_shown = box.hovered || locked;
    float       right = box.max.x - px(4) - (script ? 0.f : lock_shown ? button * 2.f : eye_shown ? button : 0.f);
    const auto  sign = [&](const std::string& text, ImU32 colour, const std::string& hint) {
        const float width = ImGui::CalcTextSize(text.c_str()).x;
        right -= width + px(6);
        const ImVec2 at(right, text_y);
        kit::AddText(draw, at, colour, kit::text(text.c_str()));
        if (box.hovered && ImGui::IsMouseHoveringRect(at, ImVec2(at.x + width + px(4), box.max.y))) kit::SetTooltip(kit::format("%s", hint.c_str()));
    };
    if (marked) sign("!", tok::error, ui_text("scene_part.needs"));
    if (item.type == SceneItemType::Object) {
        // One change makes all its neighbours "may be out of date": Details says that, the list marks only the changed ones.
        constexpr bakes::SurfaceState kUnfinished = bakes::SurfaceState::NeedsBake;
        if (lighting_marks_help(s) && ui::surface_state(s.bake->status(), static_cast<ActorId>(key.id)) == kUnfinished) {
            sign(ICON_LC_SUN, tok::text_dim, std::string(ui::surface_state_text(kUnfinished)));
        }
        if (const std::size_t scripts = script::script_count_on(doc.actors[item.index]); scripts > 0) {
            sign(ICON_LC_FILE_CODE " " + std::to_string(scripts), tok::text_dim, scripts == 1 ? "One script is on this object." : std::to_string(scripts) + " scripts are on this object.");
        }
    }
    const ImVec2 name_at(left + px(22), text_y);
    draw_name(name_at, right - px(4), kit::text(name.c_str()).c_str(), hidden ? tok::text_disabled : tok::text, hidden);
    draw_found_by(box, g_scene.rows[row], name_at, right - px(4), name);
    if (!script) {
        const RowMarks marks = draw_marks(box, selected, hidden, locked, item.type == SceneItemType::Light);
        if (marks.eye) hide(s, acted_on(s, item), !hidden);
        if (marks.lock) lock(s, acted_on(s, item), !locked);
    }
    done();
}

void set_search(Shell& s, std::string_view words) {
    g_scene.search = words;
    find_by_material(s);
    g_scene.rows_dirty = true;
}

// ---- The filter

void set_filter(Shell& s, u32 hidden_kinds, u64 material) {
    g_scene.hidden_kinds = hidden_kinds;
    g_scene.material = material;
    leave_out(s);
    g_scene.rows_dirty = true;
}

constexpr u32 kEveryKind = (1u << ui::kSceneKindCount) - 1;
constexpr u32 only_kind(SceneKind kind) { return kEveryKind & ~(1u << static_cast<u32>(kind)); }

template <std::size_t Kind>
void flip_kind(Shell& s) {
    set_filter(s, g_scene.hidden_kinds ^ (1u << Kind), g_scene.material);
}
template <std::size_t Kind>
bool kind_ticked(const Shell&) {
    return (g_scene.hidden_kinds >> Kind & 1u) == 0;
}
template <SceneKind Kind>
void show_only(Shell& s) {
    set_filter(s, g_scene.hidden_kinds == only_kind(Kind) ? 0 : only_kind(Kind), g_scene.material);
}
template <SceneKind Kind>
bool shows_only(const Shell&) {
    return g_scene.hidden_kinds == only_kind(Kind);
}

void list_everything(Shell& s) { set_filter(s, 0, 0); }
const char* nothing_left_out(const Shell&) { return filtered() ? nullptr : "Everything is in the list already"; }
const char* no_folder(const Shell&) { return g_scene.folders.empty() ? "There is no folder in the list" : nullptr; }

void ask_material(Shell& s) {
    ChooseSpec spec{.title = "List what uses which material?", .empty = "Nothing in your map has a material."};
    spec.rows.push_back({0, "Any material", {}, ICON_LC_LIST_FILTER});
    for (const ui::MaterialUse& use : ui::level_materials(s.controller)) {
        spec.rows.push_back({use.material, scene_material_name(s, use.material), std::to_string(use.actors) + (use.actors == 1 ? " object" : " objects"), ICON_LC_PALETTE});
    }
    spec.on_pick = [](Shell& shell, u64 material) { set_filter(shell, g_scene.hidden_kinds, material); };
    choose(s, std::move(spec));
}

template <std::size_t... Kinds>
void kind_entries(std::vector<MenuEntry>& out, std::index_sequence<Kinds...>) {
    static std::array<std::string, sizeof...(Kinds)> totals;   // the rows only point at them
    ((totals[Kinds] = std::to_string(g_scene.kind_totals[Kinds]),
      out.push_back({.label = ui::kSceneKindNames[Kinds], .run = flip_kind<Kinds>, .checked = kind_ticked<Kinds>, .shortcut = totals[Kinds].c_str()})),
     ...);
}

void filter_entries(Shell& s, std::vector<MenuEntry>& out) {
    out.push_back({.label = "In the list"});
    kind_entries(out, std::make_index_sequence<ui::kSceneKindCount>{});
    out.push_back({.label = "List everything", .run = list_everything, .unavailable = nothing_left_out});
    out.push_back({});
    out.push_back({.label = "Only gameplay", .run = show_only<SceneKind::Gameplay>, .checked = shows_only<SceneKind::Gameplay>});
    out.push_back({.label = "Only lights", .run = show_only<SceneKind::Lights>, .checked = shows_only<SceneKind::Lights>});
    out.push_back({.label = "Only sounds", .run = show_only<SceneKind::Sounds>, .checked = shows_only<SceneKind::Sounds>});
    out.push_back({.icon = ICON_LC_PALETTE, .label = g_scene.material == 0 ? "Only one material..." : "Material: " + scene_material_name(s, g_scene.material), .run = ask_material,
                   .tip = "scene_part.material"});
    out.push_back({});
    out.push_back({.label = "Group by type", .run = toggle_group_by_type, .checked = [](const Shell&) { return g_scene.by_type; }, .tip = "scene_part.by_type"});
    out.push_back({.icon = ICON_LC_CHEVRONS_DOWN_UP, .label = "Close all folders", .run = close_all_folders, .unavailable = no_folder});
}

void draw_filter_button(Shell& s) {
    if (kit::IconButton("##filter", ICON_LC_LIST_FILTER, "scene_part.filter", filtered())) ImGui::OpenPopup("##filter_menu");
    const ImVec2 under(ImGui::GetItemRectMin().x, ImGui::GetItemRectMax().y + px(2));
    if (!ImGui::IsPopupOpen("##filter_menu")) return;
    ImGui::SetNextWindowPos(under, ImGuiCond_Appearing);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(5), px(5)));
    const bool open = ImGui::BeginPopup("##filter_menu", ImGuiWindowFlags_NoMove);
    ImGui::PopStyleVar();
    if (!open) return;
    static std::vector<MenuEntry> entries;
    entries.clear();
    filter_entries(s, entries);
    draw_menu_entries(s, entries);
    ImGui::EndPopup();
}

void draw_header(Shell& s) {
    if (const u32 hidden = hidden_count(s); hidden > 0 || isolating(s)) {
        const float       right = ImGui::GetWindowContentRegionMax().x;
        const std::string text = std::to_string(hidden) + " hidden";
        const float       show_all_width = ImGui::CalcTextSize("Show all").x + px(16);
        ImGui::AlignTextToFramePadding();
        kit::TextColored(to_vec4(tok::text_dim), kit::text(text.c_str()));
        ImGui::SameLine(right - show_all_width - px(4));
        if (kit::Button("Show all", kit::Kind::Secondary, kit::Size::Sm)) show_all(s);
        item_tooltip("scene_part.show_all");
    }
    // Filters while typing, so it is the kit's search box and not a field that waits for Enter.
    static char typed[128];
    if (g_scene.search.empty()) typed[0] = '\0';   // another map, or a new folder took the search away
    ImGui::SetNextItemWidth(-(ImGui::GetFrameHeight() + px(8)));
    if (kit::SearchField("##scene_search", typed, sizeof typed, "Name, kind or material")) set_search(s, typed);
    ImGui::SameLine(0.f, px(4));
    draw_filter_button(s);
}

// Says that the list is not whole, with the way back.
void draw_left_out_row(Shell& s) {
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + px(8));
    ImGui::AlignTextToFramePadding();
    kit::TextColored(to_vec4(tok::accent), "Only a part is listed");
    ImGui::SameLine();
    if (kit::Button("List all", kit::Kind::Secondary, kit::Size::Sm)) list_everything(s);
}

void draw_map_settings_row(Shell& s, float height) {
    const ui::Selection& selection = s.controller.selection();
    const bool           chosen = selection.actors().empty() && selection.lights().empty() && !selection.scene_object();
    ImGui::PushID("map_settings");
    const RowBox box = row_box(chosen, height);
    if (box.pressed) {
        s.controller.clear_selection();
        g_scene.picked_folder.clear();
    }
    const float text_y = box.min.y + (height - ImGui::GetTextLineHeight()) * 0.5f;
    kit::AddText(ImGui::GetWindowDrawList(), ImVec2(box.min.x + px(8), text_y), tok::text_dim, ICON_LC_MAP);
    kit::AddText(ImGui::GetWindowDrawList(), ImVec2(box.min.x + px(30), text_y), tok::text, "Map settings");
    ImGui::PopID();
}

void scroll_to(std::size_t row, float height) {
    const float y = height * static_cast<float>(row + 1);   // Map settings is above the rows
    const float top = ImGui::GetScrollY();
    const float view = ImGui::GetWindowHeight();
    if (y < top || y + height > top + view) ImGui::SetScrollY(std::max(0.f, y - (view - height) * 0.5f));
}

void rename_key(Shell& s) {
    if (!tool_dock::map_has_keys() || !ImGui::IsKeyPressed(ImGuiKey_F2, false)) return;
    if (!g_scene.picked_folder.empty()) {
        rename_folder_row(g_scene.picked_folder);
    } else if (const std::optional<RowKey> selected = selected_key(s)) {
        const std::size_t row = row_of(s, *selected);
        if (row < g_scene.rows.size()) rename_item_row(s, g_scene.items[g_scene.rows[row].value]);
    }
}

// The visibility zones of the map itself, not those of the game's level.
bool draw_vis_zones_group(Shell& s, float height) {
    static scene_row::Group          group;
    const bool                       other = s.controller.scene_object() || !s.controller.selection().empty();   // Details shows that instead
    std::vector<scene_row::GroupRow> rows;
    for (const model::VisUserZone& zone : s.controller.document().vis_zones.user)
        rows.push_back({static_cast<u64>(zone.id), zone.name.empty() ? "Visibility zone" : zone.name, ICON_LC_SCAN_EYE, !other && ui::selected_vis_zone() == zone.id});
    bool shown = false;
    if (const auto key = scene_row::draw_group(group, "Visibility zones", rows, g_scene.search, s.controller.document_generation(), height, shown)) {
        s.controller.clear_selection();
        ui::select_vis_zone(static_cast<model::VisZoneId>(*key));
        ui::set_vis_zones_visible(true);
    }
    return shown;
}

void draw_scene(Shell& s) {
    if (!s.session().is_open()) {
        empty_hint(ICON_LC_MAP, ui_text("scene_part.no_map"));
        return;
    }
    if (s.outline.size() != s.session().document().actors.size()) return;   // rebuilt on the next edit notice
    draw_header(s);
    update_rows(s);
    rename_key(s);

    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 0.f));
    // Up to the panel's own edge, so the scrollbar stands there and never over a row.
    const float to_edge = ImGui::GetContentRegionAvail().x + ImGui::GetCurrentWindow()->WindowPadding.x;
    if (filtered()) draw_left_out_row(s);
    if (ImGui::BeginChild("##scene_rows", ImVec2(to_edge, 0), ImGuiChildFlags_None)) {
        const float height = px(25);
        if (g_scene.scroll_to_seen && g_scene.last_seen) {
            const std::size_t row = row_of(s, *g_scene.last_seen);
            if (row < g_scene.rows.size()) scroll_to(row, height);
        }
        g_scene.scroll_to_seen = false;
        if (!g_scene.scroll_to_folder.empty()) {
            const auto row = std::ranges::find_if(g_scene.rows, [](const SceneRow& r) {
                return r.type == SceneRow::Type::Folder && g_scene.folders[r.value] == g_scene.scroll_to_folder;
            });
            if (row != g_scene.rows.end()) scroll_to(static_cast<std::size_t>(row - g_scene.rows.begin()), height);
            g_scene.scroll_to_folder.clear();
        }
        draw_map_settings_row(s, height);
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(g_scene.rows.size()), height);
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd && !edited(s); ++i) {
                ImGui::SetCursorPosY(height * static_cast<float>(i + 1));   // the marks move the cursor off the grid
                const SceneRow row = g_scene.rows[static_cast<std::size_t>(i)];
                if (row.type == SceneRow::Type::Item) draw_item_row(s, static_cast<std::size_t>(i), height);
                else if (row.type == SceneRow::Type::Alike) draw_alike_row(s, row, height);
                else draw_header_row(s, row, height);
            }
        }
        ImGui::SetCursorPosY(height * static_cast<float>(g_scene.rows.size() + 1));
        bool no_objects = false;   // groups of things that are no objects, below them
        if (!filtered()) {
            no_objects |= draw_invisible_shapes_group(s, height, g_scene.search);
            no_objects |= draw_probes_group(s, height, g_scene.search);
            no_objects |= draw_vis_zones_group(s, height);
        }
        if (!g_scene.search.empty()) {
            if (g_scene.rows.empty() && !no_objects) empty_hint(ICON_LC_SEARCH, ui_text("scene_part.no_match"));
        } else {
            if (g_scene.items.empty()) empty_hint(ICON_LC_BOX, ui_text("scene_part.empty"));
            if (g_scene.material == 0 && kind_ticked<static_cast<std::size_t>(SceneKind::Lights)>(s)) draw_volumetric_lights_group(s, height);
            if (!filtered()) draw_level_parts(s, height);
        }
        const ImVec2 rest = ImGui::GetContentRegionAvail();
        ImGui::InvisibleButton("##rest", ImVec2(std::max(rest.x, 1.f), std::max(rest.y, height)));
        accept_rows(s, ui::kNoFolder);
        if (ImGui::IsItemClicked(ImGuiMouseButton_Left) && !ImGui::GetIO().KeyCtrl) s.controller.clear_selection();
        if (ImGui::BeginPopupContextItem("##rest_menu")) {
            const MenuEntry entries[] = {{.icon = ICON_LC_FOLDER, .label = "Close all folders", .run = close_all_folders},
                                         {.label = "Group by type", .run = toggle_group_by_type, .checked = [](const Shell&) { return g_scene.by_type; },
                                          .tip = "scene_part.by_type"}};
            draw_menu_entries(s, entries);
            ImGui::EndPopup();
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
}

void select_all_like(Shell& s) {
    const Ids             chosen = selection_ids(s);
    std::vector<ActorId>  actors = ui::selectable_actors(s.controller, ui::similar_actors(s.controller, chosen.actors, ui::SimilarBy::Type)).ids;
    std::vector<LightId>  lights;
    const auto&           all = s.session().document().lights;
    const ui::BakeHelpers helpers(s.session().derived_light_tags());
    const auto            like = [&](const model::SceneLight& light) { return std::pair(model::read_fields(light).kind, helpers.contains(light)); };
    std::vector<std::pair<LightKind, bool>> kinds;
    for (const model::SceneLight& light : all) {
        if (std::ranges::find(chosen.lights, light.id) != chosen.lights.end()) kinds.push_back(like(light));
    }
    for (const model::SceneLight& light : all) {
        if (!is_hidden(s, light.id) && !is_locked(s, light.id) && std::ranges::find(kinds, like(light)) != kinds.end()) lights.push_back(light.id);
    }
    s.controller.select_box(actors, lights, ui::SelectMode::Replace);
    const std::size_t count = actors.size() + lights.size();
    message(s, "Selected " + std::to_string(count) + (count == 1 ? " object." : " objects."));
}

void object_rows(Shell& s, std::vector<SearchRow>& out) {
    if (!s.session().is_open() || s.outline.size() != s.session().document().actors.size()) return;
    const auto select_object = [](Shell& shell, u64 id) {
        const ActorId actor = static_cast<ActorId>(static_cast<u32>(id));
        shell.controller.select(std::span(&actor, 1), ui::SelectMode::Replace);
        frame_selection(shell);
    };
    const auto select_lamp = [](Shell& shell, u64 id) {
        shell.controller.select_light(static_cast<LightId>(static_cast<u32>(id)), false);
        frame_selection(shell);
    };
    const model::Document& doc = s.session().document();
    for (u32 i = 0; i < doc.actors.size(); ++i) {
        out.push_back({scene_row_icon(s, i), s.outline[i].label, "Scene", select_object, static_cast<u32>(doc.actors[i].id), engine_name_of(s, i)});
    }
    const ui::BakeHelpers helpers(s.session().derived_light_tags());
    for (const model::SceneLight& light : doc.lights) {
        out.push_back({light_row_icon(light), ui::plain_light_name(light.name), helpers.contains(light) ? "Scene > Extra lights for baking" : "Scene > Lights", select_lamp,
                       static_cast<u32>(light.id)});
    }
    for (const std::string& folder : g_scene.folders) {
        out.push_back({ICON_LC_FOLDER, folder, "Scene", [](Shell& shell, u64 at) {
                           if (at < g_scene.folders.size()) select_folder(shell, g_scene.folders[static_cast<std::size_t>(at)]);
                       }, static_cast<u64>(&folder - g_scene.folders.data())});
    }
}

// ---- The object menu's folder and parent rows

// The folders any of `ids` is in, in the list's order.
std::vector<std::string> folders_of(Shell& s, const Ids& ids) {
    std::unordered_set<u64> nodes;
    for (ActorId id : ids.actors) {
        if (const model::Actor* actor = model::find_actor(s.session().document(), id)) nodes.insert(static_cast<u64>(actor->nodeid));
    }
    std::vector<std::string> out;
    for (const ui::SceneSet& set : ui::scene_data(s.controller).sets) {
        if (std::ranges::any_of(set.members, [&](u64 node) { return nodes.contains(node); })
            || std::ranges::any_of(set.lights, [&](LightId id) { return std::ranges::find(ids.lights, id) != ids.lights.end(); })) {
            out.push_back(set.name);
        }
    }
    return out;
}

// Picks one of `names` and hands it to `use` with what is selected now.
void ask_folder(Shell& s, const char* title, std::vector<std::string> names,
                Status (*use)(ui::EditorController&, std::string_view, std::span<const ActorId>, std::span<const LightId>)) {
    ChooseSpec spec{.title = title, .empty = "It is in every folder already."};
    for (std::size_t i = 0; i < names.size(); ++i) spec.rows.push_back({i, names[i], {}, ICON_LC_FOLDER});
    spec.on_pick = [names = std::move(names), use, ids = selection_ids(s)](Shell& shell, u64 at) {
        report(shell, use(shell.controller, names[static_cast<std::size_t>(at)], ids.actors, ids.lights).diagnostics());
    };
    choose(s, std::move(spec));
}

void ask_also_in_folder(Shell& s) {
    const Ids                      ids = selection_ids(s);
    const std::vector<std::string> has = ids.actors.size() + ids.lights.size() == 1 ? folders_of(s, ids) : std::vector<std::string>();
    std::vector<std::string>       names;
    for (const ui::SceneSet& set : ui::scene_data(s.controller).sets) {
        if (std::ranges::find(has, set.name) == has.end()) names.push_back(set.name);
    }
    ask_folder(s, "Also put it in which folder?", std::move(names), ui::add_to_folder);
}

void ask_out_of_folder(Shell& s) {
    const Ids                ids = selection_ids(s);
    std::vector<std::string> names = folders_of(s, ids);
    if (names.size() == 1) return report(s, ui::take_from_folder(s.controller, names.front(), ids.actors, ids.lights).diagnostics());
    ask_folder(s, "Take it out of which folder?", std::move(names), ui::take_from_folder);
}

bool has_parent(Shell& s, ActorId id) {
    const model::Actor* const actor = model::find_actor(s.session().document(), id);
    return actor != nullptr && actor->parent.has_value();
}
void leave_parent(Shell& s) { report(s, s.controller.reparent(selection_ids(s).actors, ActorId{}).diagnostics()); }

void copy_object_name(Shell& s) {
    const std::vector<ActorId> picked = selection_ids(s).actors;
    const auto&                actors = s.session().document().actors;
    const auto                 actor = picked.size() == 1 ? std::ranges::find(actors, picked.front(), &model::Actor::id) : actors.end();
    if (actor == actors.end()) return;
    kit::SetClipboard(ClipboardData(s.outline[static_cast<u32>(actor - actors.begin())].label));
    message(s, "Copied. Ctrl+V puts it where you need it.");
}

const PartRegistration kScenePart{Part::Scene, draw_scene};
const SearchSource     kSceneSearch{object_rows};

}  // namespace

void object_menu_entries(Shell& s, std::vector<MenuEntry>& out) {
    const Ids  ids = selection_ids(s);
    const bool hidden = std::ranges::all_of(ids.actors, [&](ActorId id) { return is_hidden(s, id); })
                        && std::ranges::all_of(ids.lights, [&](LightId id) { return is_hidden(s, id); });
    const bool locked = std::ranges::all_of(ids.actors, [&](ActorId id) { return is_locked(s, id); })
                        && std::ranges::all_of(ids.lights, [&](LightId id) { return is_locked(s, id); });
    std::vector<std::string>& folders = g_scene.menu_folders;
    folders = folders_of(s, ids);

    out.push_back({ICON_LC_FOCUS, "Go to", [](Shell& shell) { frame_selection(shell); }, nullptr, nullptr, command_shortcut_text(Command::FrameSelection)});
    out.push_back({ICON_LC_COPY, "Duplicate", [](Shell& shell) { run_command(shell, Command::Duplicate); }, nullptr, nullptr, command_shortcut_text(Command::Duplicate)});
    out.push_back({ICON_LC_SCISSORS, "Cut", [](Shell& shell) { run_command(shell, Command::Cut); }, nullptr, nullptr, command_shortcut_text(Command::Cut)});
    out.push_back({ICON_LC_CLIPBOARD_COPY, "Copy", [](Shell& shell) { run_command(shell, Command::Copy); }, nullptr, nullptr, command_shortcut_text(Command::Copy)});
    out.push_back({ICON_LC_TRASH_2, "Delete", [](Shell& shell) { run_command(shell, Command::Delete); }, nullptr, nullptr, command_shortcut_text(Command::Delete)});
    out.push_back({});
    if (hidden) out.push_back({ICON_LC_EYE, "Show", [](Shell& shell) { hide(shell, selection_ids(shell), false); }});
    else out.push_back({ICON_LC_EYE_OFF, "Hide", hide_selection, nullptr, nullptr, command_shortcut_text(Command::HideSelection)});
    out.push_back({locked ? ICON_LC_LOCK_OPEN : ICON_LC_LOCK, locked ? "Unlock" : "Lock", toggle_lock_selection, nullptr, nullptr,
                   command_shortcut_text(Command::LockSelection)});
    out.push_back({});
    out.push_back({ICON_LC_SQUARE_DASHED, "Select all like this", select_all_like});
    out.push_back({.icon = ICON_LC_PALETTE, .label = "Select all with its material", .run = [](Shell& shell) { select_similar(shell, ui::SimilarBy::Material); },
                   .unavailable = needs_object});
    const bool follows = std::ranges::any_of(ids.actors, [&](ActorId id) { return has_parent(s, id); });
    if (follows) out.push_back({.icon = ICON_LC_CORNER_LEFT_UP, .label = "Select what it moves with", .run = [](Shell& shell) { run_registered(shell, "select.parent"); }});
    if (const ui::SelectOutcome under = ui::children_of_selection(s.controller); !under.ids.empty() || under.hidden + under.locked != 0) {
        out.push_back({.icon = ICON_LC_CORNER_RIGHT_DOWN, .label = "Select what moves with it", .run = [](Shell& shell) { run_registered(shell, "select.children"); }});
    }
    if (folders.empty()) {
        out.push_back({ICON_LC_FOLDER_PLUS, "Put in a new folder", [](Shell& shell) { (void)new_folder(shell, selection_ids(shell)); }, nullptr, nullptr, "Ctrl+G"});
    }
    constexpr std::size_t kMostFolderRows = 4;
    for (std::size_t i = 0; i < std::min(folders.size(), kMostFolderRows); ++i) {
        out.push_back({.icon = ICON_LC_FOLDER_OPEN, .label = folders.size() == 1 ? "Select its folder" : "Select folder " + folders[i],
                       .run_item = [](Shell& shell, u64 at) { select_folder(shell, std::string(g_scene.menu_folders[static_cast<std::size_t>(at)])); }, .item = i});
    }
    if (!ui::scene_data(s.controller).sets.empty()) {
        out.push_back({.icon = ICON_LC_FOLDER_INPUT, .label = "Also put in a folder...", .run = ask_also_in_folder, .tip = "scene_part.also_in"});
    }
    if (!folders.empty()) out.push_back({.icon = ICON_LC_FOLDER_MINUS, .label = folders.size() == 1 ? "Take out of its folder" : "Take out of a folder...", .run = ask_out_of_folder});
    out.push_back({});
    out.push_back({ICON_LC_SPARKLES, "Make this object a...", ask_make_into, needs_object});
    out.push_back({ICON_LC_STAR, "Save as my own piece", save_own_piece, needs_object});
    if (follows) out.push_back({.icon = ICON_LC_UNLINK, .label = "Stop following its parent object", .run = leave_parent, .tip = "scene_part.leave_parent"});
    if (ids.actors.size() == 1) {
        out.push_back({{}, "Copy its name", copy_object_name});
        out.push_back({{}, "Copy its id", copy_object_id});
    }
}

void copy_object_id(Shell& s) {
    const std::span<const ActorId> picked = s.controller.selection().actors();
    if (picked.size() != 1) return message(s, "Click one object in the map first.");
    kit::SetClipboard(ClipboardData(std::to_string(static_cast<u32>(picked.front()))));
    message(s, "Copied. Ctrl+V puts it where you need it.");
}

void close_all_folders(Shell&) {
    g_scene.folds = {};
    g_scene.rows_dirty = true;
}

void toggle_group_by_type(Shell&) {
    g_scene.by_type = !g_scene.by_type;
    g_scene.items_dirty = true;
}

std::string new_folder(Shell& s, const ObjectIds& ids) {
    const Result<std::string> made = ui::make_folder(s.controller, ids.actors, ids.lights);
    report(s, made.diagnostics());
    if (!made.has_value()) return {};
    if (g_scene.by_type) toggle_group_by_type(s);   // that list has no folders to show it in
    if (!g_scene.search.empty()) set_search(s, {});   // the new folder's name need not match
    if (filtered()) list_everything(s);
    g_scene.folds.folders.insert(made.value());
    g_scene.picked_folder = made.value();
    g_scene.scroll_to_folder = made.value();
    rename_folder_row(made.value());
    return made.value();
}

void take_out_of_folder(Shell& s, const ObjectIds& ids) { report(s, ui::move_to_folder(s.controller, {}, ids.actors, ids.lights).diagnostics()); }

void select_folder(Shell& s, const std::string& folder) {
    if (!folder.empty()) click_folder(s, folder, false);
}

std::string folder_of(Shell& s, ActorId id) { return ui::folder_of(s.controller, id); }
std::string folder_of(Shell& s, LightId id) { return ui::folder_of(s.controller, id); }

void file_copies(Shell& s, const ObjectIds& originals, const ObjectIds& copies) {
    report(s, ui::file_copies(s.controller, originals.actors, copies.actors, originals.lights, copies.lights).diagnostics());
}

}  // namespace echo::shell

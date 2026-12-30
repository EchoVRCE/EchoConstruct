// VZ5b (VISZONES_DESIGN §8.1): the Visibility panel (zones, their mode and what each one sees) and the Inspector's
// visibility rule section. Every edit is one undo step through ui/vis_zone_panel.hpp.
#include <algorithm>
#include <ui/vis_preview.hpp>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <ui/shell_layout.hpp>
#include <ui/vis_zone_gizmos.hpp>
#include <ui/vis_zone_panel.hpp>

#include "gizmo_overlay.hpp"
#include "hierarchy_state.hpp"
#include "panels.hpp"
#include "commands.hpp"
#include "viewport_tools.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

std::string g_refusal;   // the last refused visibility edit, shown until the next one lands
std::string g_name_draft;
model::VisZoneId g_name_zone{};
bool g_name_editing = false;

void submit(Shell& s, Result<persist::AuthoredCommand> cmd, const char* label) {
    if (!cmd.has_value()) {
        g_refusal = cmd.diagnostics().empty() ? std::string("The edit was refused.") : cmd.diagnostics().front().message;
        return;
    }
    const Status status = s.controller.submit_command(std::move(cmd.value()), label);
    g_refusal = status.ok() || status.diagnostics().empty() ? std::string() : status.diagnostics().front().message;
}

void note(const Status& status) {
    g_refusal = status.ok() || status.diagnostics().empty() ? std::string() : status.diagnostics().front().message;
}

void tooltip(std::string_view text) {
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled)) kit::SetTooltip(kit::format("%.*s", static_cast<int>(text.size()), text.data()));
}

std::vector<ui::VisZoneRow> zone_rows(Shell& s) {
    ui::VisZoneGeometry& geometry = ui::vis_zone_geometry();
    geometry.refresh(s.controller.document(), s.controller.document_generation());
    return ui::vis_zone_rows(s.controller.document(), geometry.zones());
}

// The window's list, with what it compares the zones by. A drag of objects never rebuilds it: only an edit of something
// else, or newly worked out relations.
struct ZoneList {
    struct Counts {
        std::size_t tied{};   // objects
        std::size_t sees{};   // other zones
    };
    u64                         session{~u64{0}}, document{~u64{0}}, content{~u64{0}};
    std::shared_ptr<const VisRelations> relations;
    std::vector<ui::VisZoneRow> zones;
    std::vector<Counts>         counts;   // one per zone
};

const ZoneList& zone_list(Shell& s) {
    static ZoneList list;
    std::shared_ptr<const VisRelations> relations = ui::vis_relations_of(s.controller);
    const u64 session = s.session().generation(), document = s.controller.document_generation(), content = s.controller.content_revision();
    if (list.session == session && list.document == document && list.content == content && list.relations == relations) return list;
    list = {session, document, content, std::move(relations), zone_rows(s), {}};
    list.counts.resize(list.zones.size());
    std::unordered_map<model::VisZoneId, std::size_t> at;
    for (std::size_t i = 0; i < list.zones.size(); ++i) at.emplace(list.zones[i].id, i);
    for (const model::VisObjectRule& rule : s.controller.document().vis_rules) {
        for (const model::VisZoneId id : rule.zones) {
            if (const auto zone = at.find(id); zone != at.end()) ++list.counts[zone->second].tied;
        }
    }
    const VisRelations& rel = *list.relations;
    const std::size_t   n = rel.zones.size();
    for (std::size_t from = 0; from < n; ++from) {
        const auto zone = at.find(rel.zones[from]);
        if (zone == at.end()) continue;
        for (std::size_t to = 0; to < n; ++to) list.counts[zone->second].sees += to != from && rel.sees[from * n + to] != 0;
    }
    return list;
}

void draw_mode(Shell& s, const ui::VisZoneRow& zone) {
    const model::VisZoneMode modes[] = {model::VisZoneMode::Baked, model::VisZoneMode::Rules, model::VisZoneMode::AllVisible};
    ImGui::SetNextItemWidth(px(160));
    if (kit::BeginCombo(kit::label("Mode"), kit::opt_text(ui::vis_mode_label(zone.mode).data()))) {
        for (model::VisZoneMode m : modes) {
            if (m == model::VisZoneMode::Baked && !zone.stock) continue;
            if (kit::Selectable(kit::label(ui::vis_mode_label(m).data()), m == zone.mode) && m != zone.mode) {
                const model::VisZoneId ids[] = {zone.id};
                submit(s, ui::author_vis_zone_mode(s.controller.document(), ids, m, "Set visibility zone mode"), "Set visibility zone mode");
            }
            tooltip(ui::vis_mode_tooltip(m));
        }
        ImGui::EndCombo();
    }
    tooltip(ui::vis_mode_tooltip(zone.mode));
}

void draw_name(Shell& s, const ui::VisZoneRow& zone) {
    if (!g_name_editing || g_name_zone != zone.id) {
        g_name_draft = zone.name;
        g_name_zone = zone.id;
    }
    char buffer[128];
    std::snprintf(buffer, sizeof buffer, "%s", g_name_draft.c_str());
    ImGui::SetNextItemWidth(px(220));
    if (kit::InputText(kit::label("Name"), buffer, sizeof buffer)) g_name_draft = buffer;
    g_name_editing = ImGui::IsItemActive();
    if (ImGui::IsItemDeactivatedAfterEdit() && g_name_draft != zone.name) {
        submit(s, ui::author_vis_zone_name(s.controller.document(), zone.id, g_name_draft), "Rename visibility zone");
    }
}

void select_tied(Shell& s, model::VisZoneId zone) {
    const model::Document& doc = s.controller.document();
    std::vector<ActorNameHash> tied;
    for (const model::VisObjectRule& r : doc.vis_rules) {
        if (std::ranges::find(r.zones, zone) != r.zones.end()) tied.push_back(r.actor);
    }
    std::vector<ActorId> ids;
    for (const model::Actor& a : doc.actors) {
        if (std::ranges::binary_search(tied, a.nodeid)) ids.push_back(a.id);
    }
    s.controller.select(ids, ui::SelectMode::Replace);
}

void draw_tied(Shell& s, const ui::VisZoneRow& zone, std::size_t tied) {
    kit::Text(kit::format("%zu object%s tied to this zone", tied, tied == 1 ? "" : "s"));
    ImGui::SameLine();
    if (tied == 0) kit::TextDisabled("(select objects, then tie them below)");
    else if (kit::Button("Select them", kit::Kind::Secondary, kit::Size::Sm)) select_tied(s, zone.id);
}

void draw_sees(Shell& s, const ui::VisZoneRow& from, std::span<const ui::VisZoneRow> zones, const VisRelations& rel) {
    kit::SubHeading("Sees");
    kit::TextWrapped(kit::format("Objects in a ticked zone can be drawn while the camera is in %s. Untick a zone to hide it from here.", from.name.c_str()));
    const std::vector<ui::VisSeesRow> rows = ui::vis_sees_rows(s.controller.document(), rel, from.id, zones);
    if (rows.empty()) {
        kit::TextDisabled("There are no other zones.");
        return;
    }
    if (!ImGui::BeginTable("vis_sees", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                           ImVec2(0, std::max(ImGui::GetContentRegionAvail().y - ImGui::GetTextLineHeightWithSpacing(), px(220))))) return;
    kit::TableSetupColumn(kit::label("Zone"));
    kit::TableSetupColumn(kit::label("Why"), ImGuiTableColumnFlags_WidthFixed, px(80));
    kit::TableSetupColumn(kit::label(""), ImGuiTableColumnFlags_WidthFixed, px(60));
    std::vector<std::string_view> names(rows.size());
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto z = std::ranges::find(zones, rows[i].to, &ui::VisZoneRow::id);
        names[i] = z != zones.end() ? std::string_view(z->name) : std::string_view("?");
    }
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(rows.size()));
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const ui::VisSeesRow& row = rows[static_cast<std::size_t>(i)];
            ImGui::PushID(i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            bool sees = row.sees;
            const std::string label(names[static_cast<std::size_t>(i)]);
            if (kit::Checkbox(kit::gated_label(label.c_str()), &sees)) {
                submit(s, ui::author_vis_sees(s.controller.document(), from.id, row.to, sees ? model::VisSees::See : model::VisSees::Hide),
                       sees ? "Zone sees zone" : "Zone hides zone");
            }
            ImGui::TableNextColumn();
            kit::TextDisabled(kit::format("%s", ui::vis_sees_source_label(row.source).data()));
            tooltip(ui::vis_sees_source_tooltip(row.source));
            ImGui::TableNextColumn();
            if (row.source == VisSeesSource::Override && kit::Button("Reset", kit::Kind::Secondary, kit::Size::Sm)) {
                submit(s, ui::author_vis_sees(s.controller.document(), from.id, row.to, std::nullopt), "Reset what a zone sees");
            }
            ImGui::PopID();
        }
    }
    ImGui::EndTable();
}

// What the game draws from the camera or from the selected zone, read from the culling the export ships.
void draw_preview(const std::optional<model::VisZoneId>& selected) {
    kit::SubHeading("Preview");
    ui::VisPreviewSettings settings = ui::vis_preview_settings();
    int display = static_cast<int>(settings.display);
    bool changed = kit::RadioButton("Off##preview", &display, 0);
    ImGui::SameLine();
    changed |= kit::RadioButton("Ghost", &display, 1);
    tooltip("Objects the game culls from here draw dimmed and blue.");
    ImGui::SameLine();
    changed |= kit::RadioButton("Hide", &display, 2);
    tooltip("Objects the game culls from here are left out, as in game.");
    bool from_zone = settings.pinned.has_value();
    kit::BeginDisabled(!from_zone && !selected, "why.vis.no_zone");
    if (kit::Checkbox(kit::label("As the game sees it from the selected zone"), &from_zone)) {
        settings.pinned = from_zone ? selected : std::nullopt;
        changed = true;
    }
    kit::EndDisabled();
    tooltip("Off: the preview follows the camera. On: everything any cell of the zone draws.");
    settings.display = static_cast<ui::VisPreviewDisplay>(display);
    if (changed) ui::set_vis_preview_settings(settings);
    if (settings.display != ui::VisPreviewDisplay::Off) kit::TextWrapped(kit::format("%s", ui::vis_preview_hud_text(ui::viewport_vis_preview()).c_str()));
}

}  // namespace

const char* culling_zones_banner() {
    if (menus6_mutant("zones-no-banner")) return nullptr;
    return "Optional. The editor plans visibility zones for you when it exports the map. Add your own only to choose what "
           "hides from where.";
}

namespace {

// What the table's words need, a zone's name included.
float zone_table_width() {
    float width = ImGui::GetStyle().ScrollbarSize + px(2);
    for (const char* longest : {"Stock zone 000", "The game", "Stock culling", "Objects", "Sees"})
        width += ImGui::CalcTextSize(longest).x + ImGui::GetStyle().CellPadding.x * 2 + px(1);
    return width;
}

void draw_zone_table(const ZoneList& list, const std::optional<model::VisZoneId>& selected, ImVec2 size) {
    constexpr ImGuiTableFlags kFlags = ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersOuter |
                                       ImGuiTableFlags_SizingStretchProp;
    // Short of room, whose zone it is goes to the row's tooltip, so that no word is cut.
    const bool with_from = (size.x > 0 ? size.x : ImGui::GetContentRegionAvail().x) >= zone_table_width();
    if (!ImGui::BeginTable(with_from ? "vis_zones" : "vis_zones_narrow", with_from ? 5 : 4, kFlags, size)) return;
    ImGui::TableSetupScrollFreeze(0, 1);
    kit::TableSetupColumn(kit::label("Zone"), ImGuiTableColumnFlags_WidthStretch);
    if (with_from) kit::TableSetupColumn(kit::label("From"), ImGuiTableColumnFlags_WidthFixed);
    kit::TableSetupColumn(kit::label("Mode"), ImGuiTableColumnFlags_WidthFixed);
    kit::TableSetupColumn(kit::label("Objects"), ImGuiTableColumnFlags_WidthFixed);
    kit::TableSetupColumn(kit::label("Sees"), ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableHeadersRow();
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(list.zones.size()));
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const ui::VisZoneRow&   zone = list.zones[static_cast<std::size_t>(i)];
            const ZoneList::Counts& counts = list.counts[static_cast<std::size_t>(i)];
            ImGui::PushID(i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (kit::Selectable(kit::label(zone.name.c_str()), selected == zone.id, ImGuiSelectableFlags_SpanAllColumns)) {
                ui::select_vis_zone(zone.id);
                ui::set_vis_zones_visible(true);
            }
            if (!with_from) tooltip(zone.stock ? "Made by the game" : "Made by you");
            if (with_from) {
                ImGui::TableNextColumn();
                kit::TextUnformatted(zone.stock ? ui::UserText("The game") : ui::UserText("You"));
            }
            ImGui::TableNextColumn();
            kit::TextUnformatted(kit::text(ui::vis_mode_label(zone.mode).data()));
            ImGui::TableNextColumn();
            kit::Text(kit::format("%zu", counts.tied));
            ImGui::TableNextColumn();
            kit::Text(kit::format("%zu", counts.sees));
            ImGui::PopID();
        }
    }
    ImGui::EndTable();
}

void draw_selected_objects(Shell& s) {
    kit::SubHeading("When the selected objects are drawn");
    const std::optional<ActorId> lead = s.controller.selection().primary();
    const model::Actor*          actor = lead ? model::find_actor(s.controller.document(), *lead) : nullptr;
    if (actor == nullptr) return kit::TextDisabled("Select objects in the map first.");
    const std::span<const ActorId> picked = s.controller.selection().actors();
    draw_visibility_rule_section(s, *actor, std::ranges::any_of(picked, [&](ActorId id) { return actor_locked(s, id); }));
}

void draw_chosen_zone(Shell& s, const ZoneList& list, const std::optional<model::VisZoneId>& selected) {
    const auto it = selected ? std::ranges::find(list.zones, *selected, &ui::VisZoneRow::id) : list.zones.end();
    if (it == list.zones.end()) {
        if (!list.zones.empty()) kit::TextDisabled("Pick a zone in the list or click its dot in the map.");
        return draw_selected_objects(s);
    }
    const ui::VisZoneRow& zone = *it;
    ImGui::PushID("selected_zone");
    draw_name(s, zone);
    draw_mode(s, zone);
    kit::TextWrapped(kit::format("Centre %.1f, %.1f, %.1f   size %.1f x %.1f x %.1f m", zone.box.pos.x, zone.box.pos.y, zone.box.pos.z, zone.box.half.x * 2.f,
                                 zone.box.half.y * 2.f, zone.box.half.z * 2.f));
    tooltip("Drag the zone's handles in the viewport to move, resize or turn it.");
    draw_tied(s, zone, list.counts[static_cast<std::size_t>(it - list.zones.begin())].tied);
    draw_selected_objects(s);
    draw_sees(s, zone, list.zones, *list.relations);
    if (ui::vis_relations_updating(s.controller)) kit::TextDisabled("Updating what each zone sees...");
    ImGui::PopID();
}

void draw_visibility_panel(Shell& s) {
    if (const char* banner = culling_zones_banner()) kit::TextWrapped(kit::format("%s", banner));
    if (!s.session().is_open()) {
        kit::EmptyState(ICON_LC_SCAN_EYE, "No level open", "Open a level to edit its visibility zones.");
        return;
    }
    if (bool shown = ui::vis_zones_visible(); kit::Checkbox(kit::label("Show zones in the viewport"), &shown)) ui::set_vis_zones_visible(shown);
    if (kit::Button(ICON_LC_PLUS " Add zone")) note(ui::add_vis_zone(s.controller, new_vis_zone_box(s)));
    tooltip("A new zone around the selected objects, or in front of the camera. Drag its handles in the viewport to fit it.");
    const std::optional<model::VisZoneId> selected = ui::selected_vis_zone();
    ImGui::SameLine();
    kit::BeginDisabled(!selected, "why.vis.no_zone");
    if (kit::Button("Delete zone")) note(ui::delete_selected_vis_zone(s.controller));
    kit::EndDisabled();
    tooltip("Objects tied only to this zone become always visible. Undo brings it back.");
    draw_preview(selected);
    if (!g_refusal.empty()) kit::TextColored(to_vec4(tok::warn), kit::format("Not changed: %s", g_refusal.c_str()));

    const ZoneList& list = zone_list(s);
    const std::string& why = list.relations->why;
    if (!why.empty()) kit::TextWrapped(kit::format("This map ships without culling for now (%s). Zones and ties you set are kept and apply once it can be built.", why.c_str()));
    const ImVec2 room = ImGui::GetContentRegionAvail();
    const float  table_w = std::max(room.x * 0.46f, zone_table_width());
    const bool   side_by_side = room.x >= std::max(px(700), table_w + px(340));
    if (list.zones.empty()) {
        kit::EmptyState(ICON_LC_SCAN_EYE, "No visibility zones yet", "Press Add zone to start.");
    } else {
        draw_zone_table(list, selected, side_by_side ? ImVec2(table_w, std::max(room.y, px(220))) : ImVec2(0, px(180)));
        if (side_by_side) ImGui::SameLine();
    }
    ImGui::BeginGroup();
    draw_chosen_zone(s, list, selected);
    ImGui::EndGroup();
}

const PanelRegistration kVisibilityPanel{{
    .id = "Visibility",
    .title = "Visibility zones",
    .icon = ICON_LC_SCAN_EYE,
    .slot = DockSlot::Right,
    .order = 7,
    .body = draw_visibility_panel,
    .starts_closed = true,
}};

const ToolWindowRegistration kVisibilityWindow{{
    .id = "visibility",
    .title = "Visibility",
    .icon = ICON_LC_EYE,
    .group = kToolsMap,
    .order = 2,
    .size = {860, 620},
    .body = draw_visibility_panel,
}};

}  // namespace

namespace {

// The rule section's derived rows, rebuilt only when the document, the zones, the relations or the selection change.
struct VisRuleCache {
    const model::Document*      doc = nullptr;
    u64                         edit_revision = 0;
    u64                         generation = 0;
    const VisRelations*         relations = nullptr;
    ActorId                     actor{};
    std::vector<ActorId>        picked;
    std::vector<ActorNameHash>  actors;
    std::vector<ui::VisZoneRow> zones;
    ui::VisRuleView             view;
    std::string                 summary;
};
VisRuleCache g_vis_rule;

const VisRuleCache& vis_rule_rows(Shell& s, const model::Actor& actor) {
    VisRuleCache& c = g_vis_rule;
    const model::Document& doc = s.controller.document();
    const std::span<const ActorId> picked = s.controller.selection().actors();
    const std::shared_ptr<const VisRelations> rel = ui::vis_relations_of(s.controller);
    if (c.doc == &doc && c.edit_revision == s.controller.content_revision() && c.generation == s.controller.document_generation()
        && c.relations == rel.get() && c.actor == actor.id && std::ranges::equal(c.picked, picked)) {
        return c;
    }
    c.doc = &doc;
    c.edit_revision = s.controller.content_revision();
    c.generation = s.controller.document_generation();
    c.relations = rel.get();
    c.actor = actor.id;
    c.picked.assign(picked.begin(), picked.end());
    c.actors.assign(1, actor.nodeid);
    if (std::ranges::find(picked, actor.id) != picked.end()) {
        c.actors.clear();
        for (ActorId id : picked) {
            if (const model::Actor* a = model::find_actor(doc, id)) c.actors.push_back(a->nodeid);
        }
    }
    c.zones = zone_rows(s);
    c.view = ui::vis_rule_view(doc, *rel, c.actors, c.zones);
    c.summary.clear();
    for (model::VisZoneId id : c.view.zones) {
        const auto z = std::ranges::find(c.zones, id, &ui::VisZoneRow::id);
        if (!c.summary.empty()) c.summary += ", ";
        c.summary += z != c.zones.end() ? std::string_view(z->name) : std::string_view("a deleted zone");
    }
    return c;
}

}  // namespace

bool select_zone_under_mouse(Shell& s, ImVec2 image_origin) {
    if (!ui::vis_zones_visible()) return false;
    const ImVec2        image(static_cast<f32>(s.viewport.texture_width), static_cast<f32>(s.viewport.texture_height));
    const render::Mat4  view_proj = s.viewport.camera.view_proj(image.x / image.y);
    const ImVec2        mouse = ImGui::GetIO().MousePos;
    ui::VisZoneGeometry& geometry = ui::vis_zone_geometry();
    geometry.refresh(s.controller.document(), s.controller.document_generation());
    for (const ui::VisZoneShape& zone : geometry.zones()) {
        const std::optional<ImVec2> dot = to_screen(view_proj, zone.box.pos, image_origin, image);
        if (!dot || std::hypot(dot->x - mouse.x, dot->y - mouse.y) > px(12)) continue;
        s.controller.clear_selection();
        ui::select_vis_zone(zone.id);
        return true;
    }
    return false;
}

bool seen_from_zone(const Shell&) {
    const ui::VisPreviewSettings settings = ui::vis_preview_settings();
    return settings.display != ui::VisPreviewDisplay::Off && settings.pinned && settings.pinned == ui::selected_vis_zone();
}

void see_from_zone(Shell& s) {
    const std::optional<model::VisZoneId> zone = ui::selected_vis_zone();
    if (!zone) return message(s, "Click a visibility zone in the map first.");
    ui::VisPreviewSettings settings = ui::vis_preview_settings();
    if (seen_from_zone(s)) {
        settings = {.display = ui::VisPreviewDisplay::Off};
    } else {
        settings.pinned = zone;
        if (settings.display == ui::VisPreviewDisplay::Off) settings.display = ui::VisPreviewDisplay::Ghost;
    }
    ui::set_vis_preview_settings(settings);
}

void draw_visibility_rule_section(Shell& s, const model::Actor& actor, bool locked) {
    const VisRuleCache& rows = vis_rule_rows(s, actor);
    const std::vector<ActorNameHash>& actors = rows.actors;
    const std::vector<ui::VisZoneRow>& zones = rows.zones;
    const ui::VisRuleView& view = rows.view;
    const std::string& summary = rows.summary;
    const auto set = [&](ui::VisRuleChoice choice, std::span<const model::VisZoneId> tie, const char* label) {
        submit(s, ui::author_vis_rule(s.controller.document(), actors, choice, tie), label);
    };
    kit::BeginDisabled(locked, "why.object.locked");
    kit::BeginSegmented("##vis_rule");
    if (kit::SegmentButton("Auto", view.choice == ui::VisRuleChoice::Auto)) set(ui::VisRuleChoice::Auto, {}, "Set visibility to Auto");
    tooltip("Unchanged stock objects keep the level's own culling; new, changed and moving objects are always visible.");
    if (kit::SegmentButton("Always visible", view.choice == ui::VisRuleChoice::Always)) set(ui::VisRuleChoice::Always, {}, "Make always visible");
    tooltip("Never hidden, from anywhere.");
    const char* no_zones = zones.empty() ? "Add a visibility zone first." : nullptr;
    if (kit::SegmentButton("Tied to zones", view.choice == ui::VisRuleChoice::Zones, ui::shown_text(no_zones)) && view.choice != ui::VisRuleChoice::Zones) {
        if (const std::optional<model::VisZoneId> sel = ui::selected_vis_zone(); sel && std::ranges::find(zones, *sel, &ui::VisZoneRow::id) != zones.end()) {
            const model::VisZoneId tie[] = {*sel};
            set(ui::VisRuleChoice::Zones, tie, "Tie to visibility zone");
        } else {
            ImGui::OpenPopup("vis_tie_pick");
        }
    }
    if (no_zones == nullptr) tooltip("Drawn only from these zones and the zones that see them.");
    kit::EndSegmented();
    if (view.choice == ui::VisRuleChoice::Mixed) kit::TextDisabled("The selected objects have different rules; picking one sets them all.");

    if (view.choice == ui::VisRuleChoice::Zones || view.choice == ui::VisRuleChoice::Mixed) {
        ImGui::SetNextItemWidth(-1.f);
        if (kit::BeginCombo(kit::label("##vis_tie"), kit::opt_text(summary.empty() ? "Pick zones..." : summary.c_str()))) {
            for (const ui::VisZoneRow& z : zones) {
                const bool in = std::ranges::find(view.zones, z.id) != view.zones.end();
                const bool last = in && view.zones.size() == 1;
                ImGui::PushID(static_cast<int>(z.id ^ (z.id >> 32)));
                if (kit::Selectable(kit::label(z.name.c_str()), in, kit::EnabledIf{!last, "why.list.last_zone"}, ImGuiSelectableFlags_NoAutoClosePopups)) {
                    std::vector<model::VisZoneId> next = view.zones;
                    if (in) std::erase(next, z.id);
                    else next.push_back(z.id);
                    set(ui::VisRuleChoice::Zones, next, "Tie to visibility zone");
                }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
    }
    if (ImGui::BeginPopup("vis_tie_pick")) {
        kit::TextDisabled("Tie to which zone?");
        for (const ui::VisZoneRow& z : zones) {
            ImGui::PushID(static_cast<int>(z.id ^ (z.id >> 32)));
            if (kit::Selectable(kit::label(z.name.c_str()))) {
                const model::VisZoneId tie[] = {z.id};
                set(ui::VisRuleChoice::Zones, tie, "Tie to visibility zone");
            }
            ImGui::PopID();
        }
        ImGui::EndPopup();
    }
    kit::EndDisabled();
    kit::TextWrapped(kit::format("%s", view.visible_from.c_str()));
    if (ui::vis_relations_updating(s.controller)) kit::TextDisabled("Updating...");
    if (!g_refusal.empty()) kit::TextColored(to_vec4(tok::warn), kit::format("Not changed: %s", g_refusal.c_str()));
}

}  // namespace echo::shell

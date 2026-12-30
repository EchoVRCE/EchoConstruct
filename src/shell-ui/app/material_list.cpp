// Project materials (F11_DESIGN §5.1, MATERIALS_DESIGN §5.6): every Document material (custom, imported, converted;
// unused included), beside Assets. Drag a row onto a slot row of the Material panel to assign it; select a row to edit
// its Surface here, assigned or not.
#include <ui/duplicate_asset.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include <echo/renderer/preview.hpp>
#include <ui/material_ball.hpp>
#include <ui/name_rank.hpp>

#include "add_popup.hpp"
#include "bake_ui.hpp"
#include "material_editor.hpp"
#include "material_editor_view.hpp"
#include <ui/shell_layout.hpp>
#include <ui/views.hpp>

#include "material_surface.hpp"
#include "library_panel.hpp"
#include "panels.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "viewport_tools.hpp"

namespace echo::shell {
namespace {

struct Row {
    ui::MaterialSummary summary;
    std::string         name;
};

// Each row's ball (MATERIALS_DESIGN 5.6), kept in the atlas's library tiles; the least recently drawn tile is reused.
struct LibraryPictures {
    struct Tile {
        u32 index{};
        u64 serial{};   // the picture uploaded into it
    };
    std::unique_ptr<ui::BallThumbnails>     balls;
    const render::PreviewRenderer*          renderer{};
    std::string                             level;
    std::unordered_map<ResourceId, Tile>    tiles;
    std::vector<std::optional<ResourceId>>  tile_owner = std::vector<std::optional<ResourceId>>(kLibraryThumbnailTiles);
    std::vector<u64>                        tile_used = std::vector<u64>(kLibraryThumbnailTiles, 0);
    u64                                     frame{};
    int                                     drawn_frame{-1};   // the ImGui frame the table last drew in
    bool                                    uploaded{};   // one upload per frame: each waits for the last copy
    u64                                     gpu_generation{};   // C-R1: the atlas these tiles were uploaded into
    bool                                    upload_owed{};   // a drawn row's picture is not in its tile yet
};

// C-R1: a rebuilt GPU chain hands back a blank atlas, so every tile is uploaded again from its kept picture.
void forget_tiles_after_gpu_rebuild(LibraryPictures& p) {
    const u64 generation = render::gpu_generation();
    if (generation == p.gpu_generation) return;
    p.gpu_generation = generation;
    p.tiles.clear();
    std::fill(p.tile_owner.begin(), p.tile_owner.end(), std::nullopt);
    std::fill(p.tile_used.begin(), p.tile_used.end(), u64{0});
}

struct ListUi {
    u64                       revision{~0ull};
    std::vector<Row>          rows;
    std::size_t               unused{};
    std::optional<ResourceId> selected;
    std::array<char, 96>      search{};
    std::vector<std::size_t>  found;   // the rows that match `search`
    bool                      as_table{};
    NewMaterialUi             dialog;
    std::string               refusal;
    LibraryPictures           pictures;
};

ListUi& list_ui() {
    static ListUi l;
    return l;
}

const char* pass_icon(ui::MaterialPass p) {
    switch (p) {
        case ui::MaterialPass::Opaque: return ICON_LC_SQUARE;
        case ui::MaterialPass::Cutout: return ICON_LC_SCISSORS;
        case ui::MaterialPass::Translucent: return ICON_LC_DROPLET;
        case ui::MaterialPass::Additive: return ICON_LC_SUN;
        case ui::MaterialPass::Glass: return ICON_LC_GEM;
        case ui::MaterialPass::Other: break;
    }
    return ICON_LC_PALETTE;
}

void muted(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    kit::TextWrapped(kit::format("%s", text));
    ImGui::PopStyleColor();
}

void remember(ListUi& l, const Status& status) {
    l.refusal.clear();
    for (const Diagnostic& d : status.diagnostics()) {
        if (!l.refusal.empty()) l.refusal += ' ';
        l.refusal += d.message;
    }
}

void find_rows(ListUi& l) {
    l.found.clear();
    for (std::size_t i = 0; i < l.rows.size(); ++i) {
        if (ui::contains_ignore_case(l.rows[i].name, l.search.data())) l.found.push_back(i);
    }
    if (l.search[0] != '\0') std::ranges::stable_sort(l.found, {}, [&](std::size_t i) { return ui::name_rank(l.rows[i].name, l.search.data()); });
}

void rebuild(Shell& s, ListUi& l) {
    l.revision = s.content_revision;
    l.rows.clear();
    l.unused = 0;
    for (ui::MaterialSummary& m : library_rows(s.controller)) {
        Row row{std::move(m), {}};
        row.name = display_label(s.controller, row.summary);
        if (row.summary.users == 0) ++l.unused;
        l.rows.push_back(std::move(row));
    }
    if (l.selected && std::ranges::none_of(l.rows, [&](const Row& r) { return r.summary.id == *l.selected; })) l.selected.reset();
    find_rows(l);
}

void keep_balls(Shell& s, LibraryPictures& p) {
    const render::PreviewRenderer* renderer = s.renderer.get();
    const std::string&             level = s.session().settings().level_name;
    if (p.balls && p.renderer == renderer && p.level == level) return;
    if (p.balls && p.renderer == renderer) {
        p.balls->clear();
        p.level = level;
        p.tiles.clear();
        std::ranges::fill(p.tile_owner, std::nullopt);
        return;
    }
    p = LibraryPictures{};
    if (!renderer) return;
    p.renderer = renderer;
    p.level = level;
    // Lit where the material is used, else in front of the user's camera.
    p.balls = std::make_unique<ui::BallThumbnails>(s.controller, *s.renderer, [&s](u64 key) {
        const std::vector<ActorId> users = material_user_actors(s.controller, key);
        std::pair<std::optional<ActorId>, std::optional<Vec3>> where;
        if (!users.empty()) where.first = users.front();
        else where.second = s.viewport.drawn_camera.eye;
        return where;
    });
}

std::vector<u8> half_size(const std::vector<u8>& rgba) {
    constexpr u32 kOut = ui::kBallSize / 2;
    static_assert(kOut == 128, "upload_thumbnail takes 128 px tiles");
    std::vector<u8> out(std::size_t{kOut} * kOut * 4);
    for (u32 y = 0; y < kOut; ++y) {
        const u8* row0 = rgba.data() + std::size_t{2 * y} * ui::kBallSize * 4;
        const u8* row1 = row0 + std::size_t{ui::kBallSize} * 4;
        for (u32 x = 0; x < kOut; ++x) {
            for (u32 ch = 0; ch < 4; ++ch) {
                const u32 sum = row0[8 * x + ch] + row0[8 * x + 4 + ch] + row1[8 * x + ch] + row1[8 * x + 4 + ch];
                out[(std::size_t{y} * kOut + x) * 4 + ch] = static_cast<u8>((sum + 2) / 4);
            }
        }
    }
    return out;
}

std::optional<u32> picture_tile(LibraryPictures& p, const ThumbnailAtlas& atlas, ResourceId id, const ui::BallThumbnails::Picture& picture) {
    const auto found = p.tiles.find(id);
    if (picture.rgba.size() != std::size_t{ui::kBallSize} * ui::kBallSize * 4 || atlas.texture == ImTextureID{}) return std::nullopt;
    if (found != p.tiles.end() && found->second.serial == picture.serial) return found->second.index;
    if (p.uploaded) {
        p.upload_owed = true;
        return found != p.tiles.end() ? std::optional<u32>(found->second.index) : std::nullopt;
    }
    p.uploaded = true;
    u32 slot = 0;
    if (found != p.tiles.end()) {
        slot = found->second.index;
    } else {
        slot = static_cast<u32>(std::min_element(p.tile_used.begin(), p.tile_used.end()) - p.tile_used.begin());
        if (p.tile_owner[slot]) p.tiles.erase(*p.tile_owner[slot]);
    }
    p.tile_owner[slot].reset();
    p.tiles.erase(id);
    if (!upload_thumbnail(slot, half_size(picture.rgba))) {
        p.upload_owed = true;
        return std::nullopt;
    }
    p.tiles[id] = {slot, picture.serial};
    p.tile_owner[slot] = id;
    return slot;
}

void draw_ball(Shell& s, LibraryPictures& p, const ThumbnailAtlas& atlas, const ui::MaterialSummary& m, float size, bool notes = true) {
    const ui::BallThumbnails::Picture* picture = p.balls ? &p.balls->get(m.id, s.content_revision) : nullptr;
    const std::optional<u32> tile = picture ? picture_tile(p, atlas, m.id, *picture) : std::nullopt;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImDrawList*  list = ImGui::GetWindowDrawList();
    ImVec2       uv0{}, uv1{};
    if (tile) {
        p.tile_used[*tile] = p.frame;
        const f32 step = 1.f / static_cast<f32>(atlas.columns);
        uv0 = {static_cast<f32>(*tile % atlas.columns) * step, static_cast<f32>(*tile / atlas.columns) * step};
        uv1 = {uv0.x + step, uv0.y + step};
        list->AddImage(atlas.texture, at, {at.x + size, at.y + size}, uv0, uv1);
    } else {
        list->AddRectFilled(at, {at.x + size, at.y + size}, ImGui::GetColorU32(ImGuiCol_FrameBg));
        if (picture && !picture->why.empty()) list->AddLine(at, {at.x + size, at.y + size}, ImGui::GetColorU32(ImGuiCol_Border));
    }
    ImGui::Dummy({size, size});
    if (ImGui::IsItemHovered()) {
        ImGui::BeginTooltip();
        if (tile) ImGui::Image(atlas.texture, {128.f, 128.f}, uv0, uv1);
        if (!picture) kit::TextUnformatted("No preview: the viewport's renderer is not running.");
        else if (picture->rgba.empty() && picture->why.empty()) kit::TextUnformatted("Drawing a preview...");
        else if (picture->rgba.empty()) kit::Text(kit::format("No preview: %s", picture->why.c_str()));
        else kit::TextUnformatted("Its own colours and glow in an even light.");
        if (picture && picture->approximate) kit::TextDisabled("Preview approximate");
        ImGui::EndTooltip();
    }
    if (notes && !m.preview_exact) {
        ImGui::SameLine();
        kit::TextDisabled("approximate");
    }
}

// The Moving and Standing still pictures above one host's Surface, each in an atlas tile of its own.
struct SurfacePictures {
    struct Slot {
        std::optional<ui::BallRequest> asked;
        std::vector<u8>                rgba;   // a finished picture waiting for its upload
        std::string                    why;
        bool                           approximate{};
        std::optional<ResourceId>      tile_of;   // the material whose picture the tile holds
    };
    std::unique_ptr<ui::MaterialBall> ball;
    const render::PreviewRenderer*    renderer{};
    std::array<Slot, 2>               slots;   // by BallKind
    u64                               target_revision{~0ull};
    u64                               target_key{};
    // Both sides reads every placement's slots: once per document revision, not per frame.
    std::optional<ResourceId>         sides_of;
    u64                               sides_revision{~0ull};
    ui::BothSides                     sides;
    std::string                       sides_refusal;
    u64                               gpu_generation{};   // C-R1: the atlas the two tiles were uploaded into
    std::vector<ActorId>              target_selection;
    std::optional<ActorId>            target;
    std::chrono::steady_clock::time_point dragged_at{};   // the last frame a value was being dragged
};

SurfacePictures& surface_pictures(u32 host) {
    static std::array<SurfacePictures, kSurfacePictureTiles / 2> hosts;
    return hosts[std::min<std::size_t>(host, hosts.size() - 1)];
}

// The camera position is left out: a ball lit in front of the camera is not drawn again on every camera move.
bool same_request(const std::optional<ui::BallRequest>& a, const ui::BallRequest& b) {
    return a && a->material == b.material && a->revision == b.revision && a->target == b.target && a->shape == b.shape
           && a->light == b.light;
}

void picture_slot(const ThumbnailAtlas& atlas, u32 tile, const SurfacePictures::Slot& slot, ResourceId material, const char* caption,
                  const char* absent, float size) {
    ImGui::BeginGroup();
    kit::TextUnformatted(kit::text(caption));
    if (!absent && slot.tile_of == material && atlas.texture != ImTextureID{}) {
        const f32    step = 1.f / static_cast<f32>(atlas.columns);
        const ImVec2 uv0{static_cast<f32>(tile % atlas.columns) * step, static_cast<f32>(tile / atlas.columns) * step};
        ImGui::Image(atlas.texture, {size, size}, uv0, {uv0.x + step, uv0.y + step});
    } else {
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddRectFilled(at, {at.x + size, at.y + size}, ImGui::GetColorU32(ImGuiCol_FrameBg));
        ImGui::Dummy({size, size});
    }
    // Written into the picture's own space, so the rows below stay where a click aimed at them while a preview draws.
    const std::string said = absent                       ? absent
                             : !slot.why.empty()          ? slot.why
                             : slot.tile_of != material   ? "Drawing a preview..."
                             : slot.approximate           ? "Approximate"
                                                          : "";
    if (!said.empty()) {
        const ImVec2 lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
        const float  pad = px(6), wrap = size - pad * 2;
        const ImVec2 text = ImGui::CalcTextSize(said.c_str(), nullptr, false, wrap);
        const ImVec2 at(lo.x + pad, std::max(lo.y + pad, hi.y - text.y - pad));
        ImDrawList*  draw = ImGui::GetWindowDrawList();
        draw->PushClipRect(lo, hi, true);
        draw->AddRectFilled({lo.x, at.y - pad}, hi, ImGui::GetColorU32(ImGuiCol_FrameBg, 0.85f));
        draw->AddText(ImGui::GetFont(), ImGui::GetFontSize(), at, ImGui::GetColorU32(ImGuiCol_Text), said.c_str(), nullptr, wrap);
        draw->PopClipRect();
    }
    ImGui::EndGroup();
}

// A copy is always a project material; an imported or converted one is copied by its key, maps included.
void clone(Shell& s, ListUi& l, const ui::MaterialSummary& m) {
    ui::CreateMaterial request;
    if (m.origin == ui::MaterialOrigin::Custom) request.from.custom = m.id;
    else request.from.stock = m.key;
    request.label = copy_label(s.controller, m);
    Result<ResourceId> made = ui::create_material(s.controller, request);
    if (!made.has_value()) {
        remember(l, Status(std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end())));
        return;
    }
    l.refusal.clear();
    l.selected = made.value();
}

void begin_pictures(Shell& s, LibraryPictures& p) {
    if (p.drawn_frame == ImGui::GetFrameCount()) return;   // the Library and the Materials window share the pictures
    keep_balls(s, p);
    forget_tiles_after_gpu_rebuild(p);
    if (p.balls) p.balls->update();
    ++p.frame;
    p.drawn_frame = ImGui::GetFrameCount();
    p.uploaded = false;
    p.upload_owed = false;
}

const Row* row_of(const ListUi& l, std::optional<ResourceId> id) {
    const auto at = std::ranges::find_if(l.rows, [&](const Row& r) { return r.summary.id == id; });
    return at != l.rows.end() ? &*at : nullptr;
}

enum class RowAction : u8 { Copy, Duplicate, Export, SelectUsers, Delete };

struct RowActionSpec {
    RowAction   action;
    const char* icon;
    const char* label;
    const char* tip;
};
constexpr RowActionSpec kRowActions[] = {
    {RowAction::Copy, ICON_LC_COPY, "Copy", "Makes a material of your own that looks like this one. Nothing in the map changes."},
    {RowAction::Duplicate, ICON_LC_COPY_PLUS, "Duplicate asset",
     "Gives the map its own copy of this game material, under the map's own name, and points the map's uses at it. The game's material stays as it is."},
    {RowAction::Export, ICON_LC_DOWNLOAD, "Export file...", "An .ecmat file with its settings, layers and pictures, for another map or person."},
    {RowAction::SelectUsers, ICON_LC_MOUSE_POINTER_2, "Select what uses it", "Selects every object in the map that wears it."},
    {RowAction::Delete, ICON_LC_TRASH_2, "Delete", "Deletes this material from the map. Undo brings it back."},
};

// The ui_text key of why it can't run, or null.
const char* refused(const ui::MaterialSummary& m, RowAction action) {
    if (action == RowAction::SelectUsers) return m.users > 0 ? nullptr : "why.material.no_users";
    if (action != RowAction::Delete) return nullptr;
    if (m.origin != ui::MaterialOrigin::Custom) return "why.menu.stock_material";
    return m.users == 0 ? nullptr : "why.material.in_use";
}

void run_action(Shell& s, ListUi& l, const ui::MaterialSummary& m, RowAction action, std::optional<ResourceId>& picked) {
    switch (action) {
        case RowAction::Copy:
            clone(s, l, m);
            if (l.refusal.empty()) picked = l.selected;
            break;
        case RowAction::Duplicate: remember(l, ui::duplicate_asset(s.controller, m.id)); break;
        case RowAction::Export: export_material_file(s, m.id); break;
        case RowAction::SelectUsers: s.controller.select(material_user_actors(s.controller, m.key), ui::SelectMode::Replace); break;
        case RowAction::Delete: remember(l, ui::delete_material(s.controller, m.id)); break;
    }
}

// On the item drawn last: drag it onto an object, or right-click for its actions.
void row_actions(Shell& s, ListUi& l, const Row& row, std::optional<ResourceId>& picked) {
    const ui::MaterialSummary& m = row.summary;
    if (ImGui::BeginDragDropSource()) {
        ImGui::SetDragDropPayload(kCustomMaterialPayload, &m.id, sizeof m.id);
        kit::Text(kit::format("%s  %s", pass_icon(m.pass), row.name.c_str()));
        kit::TextDisabled("Drop it on an object.");
        ImGui::EndDragDropSource();
    }
    if (!ImGui::BeginPopupContextItem("row")) return;
    if (kit::MenuItem("Edit")) picked = m.id;
    for (const RowActionSpec& spec : kRowActions) {
        const char* why = refused(m, spec.action);
        if (kit::MenuItem(kit::label(spec.label), nullptr, false, kit::EnabledIf{why == nullptr, kit::text(why)})) run_action(s, l, m, spec.action, picked);
        if (why == nullptr && ImGui::IsItemHovered()) kit::SetTooltip(ui::shown_text(spec.tip));
    }
    ImGui::EndPopup();
}

// The same actions as buttons, for the material picked in the list.
void action_buttons(Shell& s, ListUi& l, std::optional<ResourceId>& picked) {
    const Row* row = row_of(l, l.selected);
    if (row == nullptr) return;
    const ui::MaterialSummary m = row->summary;   // a copy: each action changes the list
    for (const RowActionSpec& spec : kRowActions) {
        const std::string text = std::string(spec.icon) + "  " + spec.label;
        const float       width = ImGui::CalcTextSize(text.c_str()).x + ImGui::GetStyle().FramePadding.x * 2.f;
        if (&spec != kRowActions) ImGui::SameLine();
        if (&spec != kRowActions && ImGui::GetContentRegionAvail().x < width) ImGui::NewLine();
        const char* why = refused(m, spec.action);
        kit::BeginDisabled(why != nullptr, kit::text(why));
        if (kit::Button(ui::shown_text(text.c_str()))) run_action(s, l, m, spec.action, picked);
        kit::EndDisabled();
        if (why == nullptr && ImGui::IsItemHovered()) kit::SetTooltip(ui::shown_text(spec.tip));
    }
}

void material_grid(Shell& s, ListUi& l, float height, std::optional<ResourceId>& picked) {
    if (!ImGui::BeginChild("tiles", ImVec2(0.f, height))) return ImGui::EndChild();
    begin_pictures(s, l.pictures);
    const ThumbnailAtlas atlas = thumbnail_atlas();
    const ImGuiStyle&    style = ImGui::GetStyle();
    const float          pad = px(4);
    const float          picture = px(88);
    const ImVec2         tile(picture + pad * 2, picture + pad * 3 + ImGui::GetTextLineHeight() * 2);
    const int            count = static_cast<int>(l.found.size());
    const int            columns = std::max(1, static_cast<int>((ImGui::GetContentRegionAvail().x + style.ItemSpacing.x) / (tile.x + style.ItemSpacing.x)));
    ImGuiListClipper     clipper;
    clipper.Begin((count + columns - 1) / columns, tile.y + style.ItemSpacing.y);
    while (clipper.Step()) {
        for (int index = clipper.DisplayStart * columns; index < std::min(clipper.DisplayEnd * columns, count); ++index) {
            const Row& row = l.rows[l.found[static_cast<std::size_t>(index)]];
            if (index % columns != 0) ImGui::SameLine();
            ImGui::PushID(static_cast<int>(row.summary.id));
            ImGui::BeginGroup();
            const ImVec2 at = ImGui::GetCursorScreenPos();
            if (kit::Selectable(kit::label("##tile"), l.selected == row.summary.id, 0, tile)) picked = row.summary.id;
            row_actions(s, l, row, picked);
            ImGui::SetCursorScreenPos(ImVec2(at.x + pad, at.y + pad));
            draw_ball(s, l.pictures, atlas, row.summary, picture, false);
            const ImVec2 text(at.x + pad, at.y + picture + pad * 2);
            ImGui::PushClipRect(text, ImVec2(at.x + tile.x - pad, at.y + tile.y), true);
            ImGui::GetWindowDrawList()->AddText(ImGui::GetFont(), ImGui::GetFontSize(), text, ImGui::GetColorU32(ImGuiCol_Text), row.name.c_str(), nullptr, picture);
            ImGui::PopClipRect();
            ImGui::SetCursorScreenPos(at);
            ImGui::Dummy(tile);
            ImGui::EndGroup();
            if (ImGui::IsItemHovered()) kit::SetTooltip(kit::format("%s\n%s, used by %u", row.name.c_str(), pass_label(row.summary.pass), row.summary.users));
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
}

void material_table(Shell& s, ListUi& l, float height, std::optional<ResourceId>& picked) {
    constexpr ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp;
    if (!ImGui::BeginTable("materials", 6, flags, ImVec2(0.f, height))) return;
    ImGui::TableSetupScrollFreeze(0, 1);
    kit::TableSetupColumn(kit::label("Name"), ImGuiTableColumnFlags_WidthStretch, 3.f);
    kit::TableSetupColumn(kit::label("From"), ImGuiTableColumnFlags_WidthStretch, 1.2f);
    kit::TableSetupColumn(kit::label("Pass"), ImGuiTableColumnFlags_WidthStretch, 1.5f);
    kit::TableSetupColumn(kit::label("Used by"), ImGuiTableColumnFlags_WidthStretch, 1.f);
    kit::TableSetupColumn(kit::label("Preview"), ImGuiTableColumnFlags_WidthStretch, 1.f);
    kit::TableSetupColumn(kit::label("Note"), ImGuiTableColumnFlags_WidthStretch, 3.f);
    ImGui::TableHeadersRow();
    begin_pictures(s, l.pictures);
    const ThumbnailAtlas atlas = thumbnail_atlas();
    // Virtualised: a project with a thousand custom materials draws only the visible rows.
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(l.found.size()));
    while (clipper.Step()) {
        for (int index = clipper.DisplayStart; index < clipper.DisplayEnd; ++index) {
            const Row& row = l.rows[l.found[static_cast<std::size_t>(index)]];
            const ui::MaterialSummary& m = row.summary;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushID(static_cast<int>(m.id));
            if (kit::Selectable(kit::label(row.name.c_str()), l.selected == m.id, ImGuiSelectableFlags_SpanAllColumns)) picked = m.id;
            row_actions(s, l, row, picked);
            ImGui::TableNextColumn();
            kit::TextUnformatted(kit::text(origin_label(m.origin)));
            ImGui::TableNextColumn();
            kit::Text(kit::format("%s  %s", pass_icon(m.pass), pass_label(m.pass)));
            ImGui::TableNextColumn();
            kit::Text(kit::format("%u", m.users));
            ImGui::TableNextColumn();
            draw_ball(s, l.pictures, atlas, m, ImGui::GetFrameHeight() * 1.6f);
            ImGui::TableNextColumn();
            if (!m.note.empty()) {
                kit::TextDisabled(kit::format("%s", m.note.c_str()));
                if (ImGui::IsItemHovered()) kit::SetTooltip(kit::format("%s", m.note.c_str()));
            }
            ImGui::PopID();
        }
    }
    ImGui::EndTable();
}

void draw_project_materials(Shell& s) {
    poll_surface_jobs(s);
    if (!s.session().is_open()) {
        empty_hint(ICON_LC_PALETTE, "Open a level to make your own materials.");
        return;
    }
    ListUi& l = list_ui();
    if (const std::optional<ResourceId> picked = draw_map_materials(s, l.selected.value_or(ResourceId{}))) {
        l.selected = picked;
        open_material_editor(s, *picked);
    }
}

const PanelRegistration kProjectMaterialsPanel{{
    .id = "ProjectMaterials",
    .title = "Project materials",
    .icon = ICON_LC_PALETTE,
    .slot = DockSlot::Bottom,
    .order = 2,
    .body = draw_project_materials,
    .alias_of = "Library",
    .alias_tab = static_cast<int>(LibraryTab::Materials),
}};

}  // namespace

std::optional<ResourceId> draw_map_materials(Shell& s, ResourceId shown) {
    std::optional<ResourceId> picked;
    ListUi&                   l = list_ui();
    if (l.revision != s.content_revision && !s.controller.material_edit_open()) rebuild(s, l);
    l.selected = shown != ResourceId{} ? std::optional(shown) : std::nullopt;

    if (kit::Button(ICON_LC_PLUS "  New material...")) open_new_material(l.dialog, {}, codecs::EditScope::Everywhere);
    if (ImGui::IsItemHovered()) kit::SetTooltip("Starts from a preset or from any material of the game. Nothing needs to be selected.");
    ImGui::SameLine();
    if (kit::Button("Import file...")) import_material_file(s);
    if (ImGui::IsItemHovered()) kit::SetTooltip("Opens an .ecmat material file.");
    draw_new_material(s.controller, l.dialog, s.content_revision);
    if (l.dialog.created && !l.dialog.open_requested) picked = std::exchange(l.dialog.created, std::nullopt);

    if (kit::BeginSegmented("##as")) {
        if (kit::SegmentButton("Pictures", !l.as_table)) l.as_table = false;
        if (kit::SegmentButton("Table", l.as_table)) l.as_table = true;
        kit::EndSegmented();
    }
    char unused[64];
    std::snprintf(unused, sizeof unused, ICON_LC_TRASH_2 "  Delete unused (%zu)", l.unused);
    kit::BeginDisabled(l.unused == 0, "why.material.no_unused");
    if (kit::Button(ui::shown_text(unused))) remember(l, ui::delete_unused_materials(s.controller));
    kit::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        kit::SetTooltip("Unused custom materials still ship with the map. This deletes every one that nothing uses, as one undo step.");
    }

    if (l.rows.empty()) {
        muted("No materials of your own yet. New material... starts one, imported models bring theirs, and Customize makes one from what an object wears.");
    } else {
        ImGui::SetNextItemWidth(-1.f);
        if (kit::InputTextWithHint(kit::label("##search"), "Search this map's materials", l.search.data(), l.search.size())) find_rows(l);
        const float width = ImGui::GetContentRegionAvail().x;
        const float button_rows = width < px(280) ? 5.f : width < px(420) ? 3.f : width < px(680) ? 2.f : 1.f;
        const float below = row_of(l, l.selected) != nullptr ? (px(kit::size::button_h) + ImGui::GetStyle().ItemSpacing.y) * button_rows : 0.f;
        const float height = std::max(ImGui::GetFontSize() * 8.f, ImGui::GetContentRegionAvail().y - below);
        if (l.found.empty()) muted("Nothing has that name.");
        else if (l.as_table) material_table(s, l, height, picked);
        else material_grid(s, l, height, picked);
        action_buttons(s, l, picked);
    }
    if (!l.refusal.empty()) kit::TextColored(ImGui::GetStyle().Colors[ImGuiCol_PlotHistogram], kit::format("%s", l.refusal.c_str()));
    return picked;
}

void draw_project_materials_body(Shell& s) { draw_project_materials(s); }

void material_tiles_begin(Shell& s) {
    ListUi& l = list_ui();
    if (l.revision != s.content_revision && !s.controller.material_edit_open()) rebuild(s, l);
    begin_pictures(s, l.pictures);
}
std::size_t  material_tile_count() { return list_ui().rows.size(); }
MaterialTile material_tile(std::size_t i) {
    const Row& row = list_ui().rows[i];
    return {row.summary.id, row.name, row.summary.users};
}
void material_tile_menu(Shell& s, std::size_t i) {
    ListUi&                   l = list_ui();
    const ui::MaterialSummary m = l.rows[i].summary;   // a copy: each item changes the list
    const auto                tell = [&] { if (!l.refusal.empty()) message(s, l.refusal); };
    if (kit::MenuItem("Edit")) open_material_editor(s, m.id);
    if (kit::MenuItem("Make a copy")) {
        clone(s, l, m);
        tell();
    }
    if (kit::MenuItem("Select what uses this", nullptr, false, kit::EnabledIf{m.users > 0, "why.material.no_users"}))
        s.controller.select(material_user_actors(s.controller, m.key), ui::SelectMode::Replace);
    const bool own = m.origin == ui::MaterialOrigin::Custom;
    if (kit::MenuItem("Delete", nullptr, false, own ? kit::EnabledIf{m.users == 0, "why.material.in_use"} : kit::EnabledIf{false, "why.menu.stock_material"})) {
        remember(l, ui::delete_material(s.controller, m.id));
        tell();
    }
}
TilePicture material_tile_picture(Shell& s, std::size_t i) {
    ListUi& l = list_ui();
    if (!l.pictures.balls) return {};
    const ResourceId         id = l.rows[i].summary.id;
    const ThumbnailAtlas     atlas = thumbnail_atlas();
    const std::optional<u32> tile = picture_tile(l.pictures, atlas, id, l.pictures.balls->get(id, s.content_revision));
    if (!tile) return {};
    l.pictures.tile_used[*tile] = l.pictures.frame;
    const f32    step = 1.f / static_cast<f32>(atlas.columns);
    const ImVec2 uv0{static_cast<f32>(*tile % atlas.columns) * step, static_cast<f32>(*tile / atlas.columns) * step};
    return {atlas.texture, uv0, {uv0.x + step, uv0.y + step}};
}

namespace {

// A combo a GUI selftest can click: `key` is the closed combo, `key.<word>` each row of the open list.
template <typename Enum, std::size_t N>
void pick_ball_look(const char* label, const char* key, const char* tip, const std::array<const char*, N>& labels,
                    const std::array<const char*, N>& words, Enum& value) {
    const auto at = static_cast<std::size_t>(value);
    const bool open = kit::BeginCombo(kit::gated_label(label), kit::opt_text(labels[at]));
    if (click_rect_recording()) record_click_rect(key);
    if (!open && ImGui::IsItemHovered()) kit::SetTooltip(kit::format("%s", tip));
    if (!open) return;
    for (std::size_t i = 0; i < N; ++i) {
        if (kit::Selectable(kit::label(labels[i]), i == at)) value = static_cast<Enum>(i);
        if (click_rect_recording()) record_click_rect(std::string(key) + "." + words[i]);
    }
    ImGui::EndCombo();
}

MaterialBallProbe g_ball_probe;

}  // namespace

void draw_surface_pictures(Shell& s, u32 host, const ui::MaterialSummary& m) {
    SurfacePictures& p = surface_pictures(host);
    if (p.renderer != s.renderer.get()) {
        p = SurfacePictures{};
        p.renderer = s.renderer.get();
        if (s.renderer) p.ball = std::make_unique<ui::MaterialBall>(s.controller, *s.renderer);
    }
    if (!p.ball) {
        muted("No preview: the viewport's renderer is not running.");
        return;
    }
    const std::span<const ActorId> selected = s.controller.selection().actors();
    const bool dragging = s.controller.material_edit_open();   // a value: neither who wears it nor its faces change
    const auto now = std::chrono::steady_clock::now();
    if (dragging) p.dragged_at = now;
    if ((p.target_revision != s.content_revision && !dragging) || p.target_key != m.key || !std::ranges::equal(p.target_selection, selected)) {
        p.target_revision = s.content_revision;
        p.target_key = m.key;
        p.target_selection.assign(selected.begin(), selected.end());
        p.target = picture_target(s.controller, selected, m.key);
    }
    if (const u64 generation = render::gpu_generation(); generation != p.gpu_generation) {
        p.gpu_generation = generation;
        for (SurfacePictures::Slot& slot : p.slots) slot = {};   // asked again, drawn again, uploaded into the new atlas
    }
    for (ui::BallImage& image : p.ball->take_done()) {
        SurfacePictures::Slot& slot = p.slots[static_cast<std::size_t>(image.req.kind)];
        if (!slot.asked || image.req.material != slot.asked->material) continue;
        slot.rgba = std::move(image.rgba);
        slot.why = std::move(image.why);
        slot.approximate = image.approximate;
        if (slot.rgba.empty()) slot.tile_of.reset();
    }
    for (const ui::BallKind kind : {ui::BallKind::Moving, ui::BallKind::Still}) {
        SurfacePictures::Slot& slot = p.slots[static_cast<std::size_t>(kind)];
        if (slot.asked && slot.asked->material != m.id) slot = {};
        if (kind == ui::BallKind::Still && !p.target) {
            slot = {};
            continue;
        }
        // Once per drag, after it: each picture streams the map's textures for its own camera, and the map view streams them back.
        if (slot.asked && now - p.dragged_at < std::chrono::milliseconds(300)) continue;
        ui::BallRequest req{m.id, s.content_revision, kind, p.target, p.target ? std::nullopt : std::optional(s.viewport.drawn_camera.eye)};
        if (kind == ui::BallKind::Moving) req.shape = ui::preview_look().shape, req.light = ui::preview_look().light;
        if (same_request(slot.asked, req)) continue;
        slot.asked = req;
        p.ball->request(req);
        if (kind == ui::BallKind::Moving) g_ball_probe = {req.shape, req.light, g_ball_probe.moving_requests + 1};
    }
    // One upload a frame: each waits for the last copy.
    for (std::size_t kind = 0; kind < p.slots.size(); ++kind) {
        SurfacePictures::Slot& slot = p.slots[kind];
        if (slot.rgba.size() != std::size_t{ui::kBallSize} * ui::kBallSize * 4) continue;
        if (upload_thumbnail(kLibraryThumbnailTiles + 2 * host + static_cast<u32>(kind), half_size(slot.rgba))) {
            slot.tile_of = slot.asked->material;
            slot.rgba.clear();
        }
        break;
    }
    const ThumbnailAtlas atlas = thumbnail_atlas();
    const float          size = px(128);
    picture_slot(atlas, kLibraryThumbnailTiles + 2 * host, p.slots[0], m.id, "Moving", nullptr, size);
    if (ImGui::IsItemHovered()) kit::SetTooltip("The material on its own. Light, beside it, chooses an even light or the one in the level.");
    ImGui::SameLine();
    picture_slot(atlas, kLibraryThumbnailTiles + 2 * host + 1, p.slots[1], m.id, "Standing still", p.target ? nullptr : ui::kBallNoTarget, size);
    if (ImGui::IsItemHovered()) kit::SetTooltip("The selected object as the viewport draws it, with its baked light.");

    ImGui::SameLine();
    if (ImGui::GetContentRegionAvail().x < px(230)) ImGui::NewLine();
    ImGui::BeginGroup();
    ImGui::Dummy({0, ImGui::GetTextLineHeight()});
    ImGui::SetNextItemWidth(px(150));
    pick_ball_look("Shape", "material.ball.shape", "The shape the moving picture draws the material on.", ui::kBallShapeLabels,
                   ui::kBallShapeKeys, ui::preview_look().shape);
    ImGui::SetNextItemWidth(px(150));
    pick_ball_look("Light", "material.ball.light",
                   "Neutral: an even light, so colours, textures and glow show the same wherever the material goes.\n"
                   "Here in the level: the light and reflections where it is used, with its shine. A material only\n"
                   "objects that never move wear is dark there: look at Standing still.",
                   ui::kBallLightLabels, ui::kBallLightKeys, ui::preview_look().light);

    if (p.sides_of != m.id || (p.sides_revision != s.content_revision && !dragging)) {
        p.sides_of = m.id;
        p.sides_revision = s.content_revision;
        p.sides = ui::both_sides_of(s.controller, m.id);
    }
    bool both_sides = p.sides.on;
    kit::BeginDisabled(!p.sides.available, "why.material.one_sided");
    if (kit::Checkbox(kit::label("Both sides"), &both_sides)) {
        const Status done = ui::set_both_sides(s.controller, m.id, both_sides);
        p.sides_refusal = done.ok() ? std::string() : done.diagnostics().front().message;
        p.sides_revision = ~0ull;
    }
    kit::EndDisabled();
    if (click_rect_recording()) record_click_rect("material.both_sides");
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (p.sides.available) {
            kit::SetTooltip(kit::format("Draws the faces from behind too: %u faces of imported models get a back face.", p.sides.fronts));
        } else {
            kit::SetTooltip(kit::format("%s", p.sides.why.c_str()));
        }
    }
    ImGui::EndGroup();
    if (!p.sides_refusal.empty()) kit::TextWrapped(kit::format("%s", p.sides_refusal.c_str()));
}

void tick_material_layer_bakes(Shell& s) { tick_material_layer_bakes(s.controller); }

}  // namespace echo::shell

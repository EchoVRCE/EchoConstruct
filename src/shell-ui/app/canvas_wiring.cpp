// UI_GIZMOS U4 (design §8.6): the level's canvases handed to the renderer, which rasterises them and binds the
// Override ones on their receivers' meshes.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <string>

#include <echo/codecs/ui_canvas.hpp>
#include <echo/document-model/ui_canvas_edits.hpp>
#include <echo/persistence/canvas_edits.hpp>
#include <echo/renderer/canvas_layout.hpp>
#include <echo/renderer/canvas_bind.hpp>
#include <echo/renderer/canvas_raster.hpp>
#include <ui/game_names.hpp>
#include <ui/id_name_snapshot.hpp>
#include <ui/canvas_set.hpp>
#include <ui/gamemode_screen.hpp>
#include <ui/material_api.hpp>
#include <ui/screen_edits.hpp>
#include <ui/screen_model.hpp>
#include <ui/screen_catalog.hpp>
#include <ui/object_names.hpp>
#include <ui/shell_layout.hpp>
#include <ui/transform_gesture.hpp>

#include "gizmo_overlay.hpp"
#include "graph_page.hpp"
#include "graph_panel.hpp"
#include "screens_page.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "ui_mode.hpp"
#include "kit_imgui.hpp"
#include "viewport_tools.hpp"

namespace echo::shell {
namespace {

std::unique_ptr<ui::CanvasCorpus> g_corpus;

// Set by a delta that can change which canvases show where or what they hold; read at the next viewport frame,
// after the renderer has taken the same deltas.
bool g_canvases_stale = false;
// A raster that keeps saying it has work but renders nothing (no pipeline, say) stops holding the viewport live. Only
// the frames it could have rendered in count: a bake that holds it back never uses them up.
constexpr u32 kStallFrames = 240;
u64 g_rendered_seen = 0;
u64 g_frames_seen = 0;
u64 g_blocked_seen = 0;
u32 g_frames_without_progress = 0;

// What the inspector reports: each actor's canvases as indices into the bound set.
std::map<ActorId, std::vector<ui::BoundCanvas>> g_actor_canvases;
std::shared_ptr<const render::CanvasSet>        g_bound;
std::vector<ActorId>                            g_draw_actor;   // per g_bound draw: the actor carrying its row
u64                                             g_wirings = 0;  // how often g_bound was made

struct ScreenMiddle {
    std::optional<ActorId> actor;
    u64                    wiring{};
    std::optional<Vec3>    middle;
};
ScreenMiddle g_screen_middle;
std::vector<u32>                                g_draw_row;     // per g_bound draw: its CanvasRowSet row
std::vector<u32>                                g_draw_source;  // per g_bound draw: the row whose canvas it shows
std::vector<ui::ScreenPageGroup>                g_pages;
std::vector<ui::KioskSpot>                      g_kiosk_spots;
std::vector<ui::PagePick>                       g_draw_pick;    // per g_bound draw
std::set<ui::PagePick>                          g_page_picks;   // the page each multi-page screen shows; none: stock
std::map<std::string, std::set<ui::PagePick>>   g_picks_of_map; // the picks of the maps opened before, by map name
std::string                                     g_picks_map;    // whose picks g_page_picks holds
std::vector<ui::PointerMeshRow>                 g_pointer_meshes;   // the level's carried CR15PointerMeshCR rows
const model::CarriedSet*                        g_meshes_of{};
std::size_t                                     g_meshes_files{};
std::filesystem::path                           g_meshes_first;     // the first carried file: another level's differs

void refresh_pointer_meshes(Shell& s) {
    const model::CarriedSet& carried = s.session().carried();
    const std::filesystem::path first = carried.files.empty() ? std::filesystem::path() : std::filesystem::path(carried.files.front().locator);
    if (g_meshes_of == &carried && g_meshes_files == carried.files.size() && g_meshes_first == first) return;
    g_meshes_of = &carried;
    g_meshes_files = carried.files.size();
    g_meshes_first = first;
    const std::filesystem::path corpus = s.session().corpus();
    g_pointer_meshes = ui::carried_pointer_meshes(carried, [&](const model::CarriedFile& file, std::vector<u8>& out) {
        std::ifstream in(corpus / file.locator, std::ios::binary);
        out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        return !out.empty();
    });
}

// A map opened again shows the pages it was left on.
void follow_map_picks(const std::string& map) {
    if (map == g_picks_map) return;
    g_picks_of_map[g_picks_map] = std::move(g_page_picks);
    g_page_picks = g_picks_of_map[map];
    g_picks_map = map;
}

// Shows page `pick` of the pages keyed `keys`: a pick equal to the stock page leaves no pick behind.
void pick_page(std::span<const ui::PagePick> keys, u32 pick, u32 stock) {
    for (const ui::PagePick& k : keys) g_page_picks.erase(k);
    if (pick != stock && pick < keys.size()) g_page_picks.insert(keys[pick]);
    g_canvases_stale = true;
}
ui::MenuCanvases                                g_menus;        // read once per corpus
ui::ScreenCatalog                               g_catalog;

}  // namespace

void wire_canvases(Shell& s) {
    if (!s.renderer) return;
    const std::filesystem::path& corpus = s.session().corpus();
    if (!g_corpus || g_corpus->root != corpus) {
        render::CanvasRaster* raster = render::canvas_raster_of(*s.renderer);
        if (raster == nullptr) return;   // not the D3D12 preview
        g_corpus = std::make_unique<ui::CanvasCorpus>(corpus);
        g_menus = ui::menu_canvases(*g_corpus);
        g_page_picks.clear();
        g_picks_of_map.clear();
        raster->clear_preview(render::PreviewSlot::Page);
        raster->clear_preview(render::PreviewSlot::Library);
    }
    // Every time: a view rebuilt after a graphics driver restart has a new raster without sources.
    if (render::CanvasRaster* raster = render::canvas_raster_of(*s.renderer)) raster->set_sources(g_corpus->sources());
    refresh_pointer_meshes(s);
    follow_map_picks(s.session().map_name());
    std::vector<ui::PointerMeshRow> meshes = ui::pointer_meshes(s.session().document());
    meshes.insert(meshes.end(), g_pointer_meshes.begin(), g_pointer_meshes.end());
    ui::LevelCanvases bound = ui::bind_level_canvases(*s.renderer, s.session().document(), *g_corpus,
                                                       [&s] { return foundation::IdNamerSources{ui::snapshot_id_names(s.session().document(), s.session().names()), ui::game_name_source(s.session().names_shared())}; },
                                                       g_page_picks, meshes, ui::kiosk_pages(s.session().document()));
    const render::CanvasBind* bind = render::canvas_bind_of(*s.renderer);
    g_catalog = ui::build_screen_catalog(ui::canvas_rows(s.session().document()), bound,
                                         bind != nullptr ? bind->shown_placements() : std::span<const u32>{}, *g_corpus, g_menus);
    g_actor_canvases = std::move(bound.by_actor);
    g_bound = std::move(bound.set);
    ++g_wirings;
    g_draw_actor = std::move(bound.draw_actor);
    g_draw_row = std::move(bound.draw_row);
    g_draw_source = std::move(bound.draw_source);
    g_pages = std::move(bound.pages);
    g_draw_pick = std::move(bound.draw_pick);
    g_kiosk_spots = std::move(bound.kiosk_spots);
    if (!bound.status.ok())
        for (const Diagnostic& d : bound.status.diagnostics()) log(s, LogLevel::Warning, "Canvases: " + d.message);
    g_canvases_stale = false;
    g_frames_without_progress = 0;
}

// A moved screen actor rebinds (m1): its world canvas follows it and a kiosk page re-picks its nearest surface.
void note_canvas_deltas(std::span<const model::SceneDelta> deltas) {
    for (const model::SceneDelta& d : deltas) {
        if (d.kind == model::DeltaKind::TransformChanged) {
            if (g_actor_canvases.contains(d.actor)) g_canvases_stale = true;
        } else if (d.kind != model::DeltaKind::LookChanged && d.kind != model::DeltaKind::LightChanged) {
            g_canvases_stale = true;
        }
    }
}

const ui::ScreenCatalog& screen_catalog() { return g_catalog; }

const render::CanvasDraw* stand_in_screen(u64 texture, std::size_t nth) {
    if (!g_bound) return nullptr;
    for (const render::CanvasDraw& d : g_bound->draws)
        if (d.texture == texture && d.curve && nth-- == 0) return &d;
    return nullptr;
}

std::shared_ptr<const ui::CanvasParts> canvas_parts(Shell& s, u64 canvas, const ui::ScreenStart& start) {
    return g_corpus ? g_corpus->layouts->get(s.session().document(), canvas, start).parts : nullptr;
}

ui::ScreenStart screen_start_of(Shell& s, ActorId actor, u32 actor_row) {
    const model::Document& doc = s.session().document();
    const model::Actor*    found = model::find_actor(doc, actor);
    if (found == nullptr) return {};
    for (const ui::gamemode::ScreenCanvas& row : ui::gamemode::screen_canvas_rows(doc, *found))
        if (row.row == actor_row) return ui::screen_start(*found, row.component.symbol, ui::screen_page_steps(doc));
    return {};
}

static const std::vector<ui::ScreenWriter>& screen_writers_of(Shell& s, ActorId actor, u32 actor_row) {
    struct Key {
        ActorId     actor{};
        u32         row{};
        u64         generation{}, revision{}, graphs{};
        std::string map;
        bool        operator==(const Key&) const = default;
    };
    static std::optional<Key>            built;
    static std::vector<ui::ScreenWriter> writers;
    const std::shared_ptr<script::GraphStore>& own = s.session().graphs();
    Key now{actor, actor_row, s.controller.document_generation(), s.controller.edit_revision(), own ? own->revision() : 0, s.session().export_map_name()};
    if (built == now) return writers;
    writers.clear();
    const model::Document& doc = s.session().document();
    if (const model::Actor* found = model::find_actor(doc, actor)) {
        for (const ui::gamemode::ScreenCanvas& row : ui::gamemode::screen_canvas_rows(doc, *found))
            if (row.row == actor_row) writers = ui::screen_writers(doc, *found, row.component.symbol, screen_start_of(s, actor, actor_row), own.get(), now.map);
    }
    built = std::move(now);
    return writers;
}

void draw_script_writes(Shell& s, ActorId actor, u32 actor_row, u64 element, bool picture) {
    const std::vector<ui::ScreenWriter>& all = screen_writers_of(s, actor, actor_row);
    const auto writer = std::ranges::find_if(all, [&](const ui::ScreenWriter& w) { return w.element == element && w.picture == picture; });
    if (writer == all.end()) return;
    kit::TextWrapped(kit::format("A script writes this %s %s.", picture ? "picture" : "text", writer->at_start ? "when the level starts" : "while you play"));
    if (!kit::TextLink(kit::label(picture ? "Open the script###picture_script" : "Open the script###text_script"))) return;
    if (!writer->own_script.empty()) open_script_page(s, writer->own_script);
    else if (new_layout()) open_workspace(s, "script", writer->script);
    else graph_panel_open_stock(writer->script);
}

const void* show_canvas_preview(Shell& s, render::PreviewSlot slot, u64 canvas, const ui::ScreenStart& start) {
    if (!s.renderer || !g_corpus) return nullptr;
    render::CanvasRaster* raster = render::canvas_raster_of(*s.renderer);
    if (raster == nullptr) return nullptr;
    // The layout cache hands back the same quads until this canvas's edits change, so this re-renders only on an edit.
    const ui::CanvasLayout layout = g_corpus->layouts->get(s.session().document(), canvas, start);
    static std::array<const void*, render::kPreviewSlots> shown{};
    auto& last = shown[static_cast<std::size_t>(slot)];
    if (last != layout.quads.get()) g_frames_without_progress = 0;   // new work: the stall guard starts over
    last = layout.quads.get();
    raster->set_preview(slot, layout.quads, layout.reason, canvas != 0 ? canvas : 1);
    return last;
}

void clear_canvas_previews(Shell& s) {
    render::CanvasRaster* raster = s.renderer ? render::canvas_raster_of(*s.renderer) : nullptr;
    if (raster == nullptr) return;
    raster->clear_preview(render::PreviewSlot::Page);
    raster->clear_preview(render::PreviewSlot::Library);
}

render::CanvasStatus canvas_preview_status(Shell& s, render::PreviewSlot slot) {
    render::CanvasRaster* raster = s.renderer ? render::canvas_raster_of(*s.renderer) : nullptr;
    return raster != nullptr ? raster->preview_status(slot) : render::CanvasStatus{};
}

ImTextureID canvas_preview_texture(Shell& s, render::PreviewSlot slot) {
    render::CanvasRaster* raster = s.renderer ? render::canvas_raster_of(*s.renderer) : nullptr;
    if (raster == nullptr || raster->preview_status(slot).state == render::CanvasStatus::State::None) return {};
    return canvas_texture([raster, slot] { return raster->preview_resource(slot); });
}

ImTextureID canvas_thumbnail(Shell& s, u64 canvas) {
    render::CanvasRaster* raster = s.renderer ? render::canvas_raster_of(*s.renderer) : nullptr;
    if (raster == nullptr || !g_bound) return {};
    raster->request_preview(canvas);
    // Looked up again when the view is written: a rewire during the renderer's frame may move the canvas.
    return canvas_texture([raster, canvas]() -> ID3D12Resource* {
        if (!g_bound) return nullptr;
        for (std::size_t i = 0; i < g_bound->canvases.size(); ++i) {
            if (!g_bound->canvases[i] || g_bound->canvases[i]->canvas != canvas) continue;
            (void)raster->srv(i);   // counts as shown, so the pool keeps it
            return raster->resource(i);
        }
        return nullptr;
    });
}

bool canvas_wiring_busy(Shell& s) {
    if (g_canvases_stale) return true;
    if (!game_ui_on(s)) return false;
    render::CanvasRaster* raster = s.renderer ? render::canvas_raster_of(*s.renderer) : nullptr;
    return raster != nullptr && raster->work_queued() && g_frames_without_progress < kStallFrames;
}

std::string screen_name(Shell& s, std::optional<ActorId> actor, u64 canvas) {
    const model::Document& doc = s.session().document();
    const model::Actor*    found = actor ? model::find_actor(doc, *actor) : nullptr;
    if (found != nullptr) {
        const auto& given = s.controller.editor_labels();   // "Screen 3" of the Scene list
        if (const auto label = given.find(static_cast<u64>(found->nodeid)); label != given.end()) return label->second;
        if (!found->name.empty()) return ui::shown_object_name(*found);
    }
    if (canvas == 0 && found != nullptr) {
        const auto entry = std::ranges::find_if(g_catalog.level, [&](const ui::ScreenEntry& e) { return e.actor == actor; });
        if (entry == g_catalog.level.end()) return ui::shown_object_name(*found);
        canvas = entry->canvas;
    }
    // An edited screen shows the actor's own copy, whose id has no name: it is called what the game's canvas is.
    const std::string engine = foundation::id_name(model::canvas_source(doc, canvas), foundation::IdKind::Asset);
    if (engine.starts_with("unnamed ")) return "Screen " + engine.substr(engine.find_last_of(' ') + 1);
    const std::string plain = ui::plain_object_name(engine.starts_with('~') ? engine.substr(1) : engine);
    return plain.empty() ? "Screen" : plain;
}

std::optional<ScreenTarget> screen_target(Shell& s, ActorId picked) {
    if (!s.renderer || !g_bound) return std::nullopt;
    const render::SceneData& scene = s.renderer->scene();
    const auto on_picked = [&](u32 placement) {
        return placement < scene.placement_actor.size() && scene.actor_ids[scene.placement_actor[placement]] == picked;
    };
    std::optional<std::size_t> best;
    int                        best_rank = 0;
    for (std::size_t d = 0; d < g_bound->draws.size() && d < g_draw_actor.size(); ++d) {
        const render::CanvasDraw& draw = g_bound->draws[d];
        const bool carries = g_draw_actor[d] == picked;
        const bool shows = std::any_of(draw.placements.begin(), draw.placements.end(), on_picked);
        const bool visible = shows || (carries && (draw.curve || draw.mode == render::CanvasDrawMode::Free));
        const int  rank = visible ? (carries ? 3 : 2) : carries ? 1 : 0;
        if (rank > best_rank) best = d, best_rank = rank;
    }
    if (!best) return std::nullopt;
    const auto entry = std::find_if(g_catalog.level.begin(), g_catalog.level.end(), [&](const ui::ScreenEntry& e) { return e.row == g_draw_source[*best]; });
    if (entry == g_catalog.level.end() || !entry->actor) return std::nullopt;
    return ScreenTarget{*entry->actor, entry->row, entry->actor_row, entry->canvas, screen_name(s, entry->actor, entry->canvas), *entry->actor != picked, entry->editable};
}

namespace {

std::shared_ptr<const ui::ScreenView> view_of(Shell& s, const ScreenTarget& target) {
    const model::Actor* actor = model::find_actor(s.session().document(), target.actor);
    if (actor == nullptr) return nullptr;
    for (const ui::gamemode::ScreenCanvas& row : ui::gamemode::screen_canvas_rows(s.session().document(), *actor))
        if (row.row == target.actor_row) return row.view;
    return nullptr;
}

const codecs::CanvasField* field_named(const codecs::CanvasElement& e, std::string_view path) {
    const auto at = std::find_if(e.fields.begin(), e.fields.end(), [&](const codecs::CanvasField& f) { return f.path == path; });
    return at != e.fields.end() ? &*at : nullptr;
}

Status set_fields(Shell& s, const ScreenTarget& target, std::vector<persist::CanvasValue> values, const char* label) {
    Result<persist::AuthoredCommand> cmd = persist::author_actor_canvas_edits(s.session().document(), target.actor, std::move(values), label, target.actor_row);
    if (!cmd.ok()) return Status(std::vector<Diagnostic>(cmd.diagnostics().begin(), cmd.diagnostics().end()));
    return s.controller.submit_command(std::move(cmd.value()), label);
}

Status set_field(Shell& s, const ScreenTarget& target, u64 element, const char* path, std::vector<u8> value, const char* label) {
    return set_fields(s, target, {{element, path, std::move(value)}}, label);
}

}  // namespace

std::vector<ScreenPart> screen_parts(Shell& s, const ScreenTarget& target) {
    std::vector<ScreenPart> out;
    const std::shared_ptr<const ui::ScreenView> view = view_of(s, target);
    if (view == nullptr) return out;
    for (std::size_t i = 0; i < view->doc.elements.size(); ++i) {
        const codecs::CanvasElement& e = view->doc.elements[i];
        ScreenPart part;
        part.element = e.name_sym;
        part.name = ui::screen_edits::given_name(s.session().document(), target.canvas, e.name_sym);
        if (part.name.empty()) part.name = foundation::id_name(e.name_sym, foundation::IdKind::Element);
        if (const codecs::CanvasField* text = field_named(e, "text")) {
            const char* at = reinterpret_cast<const char*>(view->doc.bytes.data() + text->offset);
            part.text = std::string(at, strnlen(at, text->width));
            part.text_room = text->width - 1;
        }
        if (const codecs::CanvasField* colour = field_named(e, "rgba"); colour != nullptr && colour->width == 16)
            part.colour = model::canvas_f32x4({view->doc.bytes.data() + colour->offset, 16});
        part.image = e.kind_code == static_cast<u32>(codecs::UiPrimType::Sprite) && field_named(e, "resource") != nullptr && field_named(e, "uv") != nullptr;
        part.hidden = ui::screen_edits::is_hidden(*view, i);
        if (part.text || part.colour || part.image) out.push_back(std::move(part));
    }
    return out;
}

Status set_screen_text(Shell& s, const ScreenTarget& target, u64 element, std::string_view text) {
    const std::shared_ptr<const ui::ScreenView> view = view_of(s, target);
    if (view != nullptr)
        if (const auto e = std::ranges::find(view->doc.elements, element, &codecs::CanvasElement::name_sym); e != view->doc.elements.end())
            return set_fields(s, target, ui::screen_edits::text_values(view->doc, *e, text), "Edit screen text");
    return set_field(s, target, element, "text", model::canvas_text_bytes(text), "Edit screen text");
}

Status set_screen_colour(Shell& s, const ScreenTarget& target, u64 element, const std::array<f32, 4>& rgba) {
    return set_field(s, target, element, "rgba", model::canvas_f32_bytes(rgba), "Edit screen colour");
}

Status set_screen_image(Shell& s, const ScreenTarget& target, u64 element, ui::screen_edits::OwnImage image) {
    return ui::screen_edits::replace_image(s.controller, target.actor, target.actor_row, element, std::move(image));
}

static std::vector<ScreenPageRef> page_refs(Shell& s, const std::vector<std::pair<ActorId, u32>>& pages, std::size_t first) {
    std::vector<ScreenPageRef> out;
    for (std::size_t i = 0; i < pages.size(); ++i) {
        const auto& [a, r] = pages[i];
        const auto entry = std::find_if(g_catalog.level.begin(), g_catalog.level.end(), [row = r](const ui::ScreenEntry& e) { return e.row == row; });
        if (entry == g_catalog.level.end()) continue;
        out.push_back({a, r, entry->canvas, "Page " + std::to_string(out.size() + 1) + ": " + screen_name(s, a, entry->canvas), i == first});
    }
    return out;
}

std::vector<KioskPages> level_kiosks(Shell& s) {
    std::vector<KioskPages> out;
    const auto add = [&](const std::vector<std::pair<ActorId, u32>>& pages, u32 shown, u32 stock, bool in_viewport) {
        if (pages.size() < 2 || shown >= pages.size() || stock >= pages.size()) return;
        KioskPages k{page_refs(s, pages, stock), pages[shown].second, pages[stock].second, in_viewport};
        if (k.pages.size() > 1) out.push_back(std::move(k));
    };
    for (const ui::ScreenPageGroup& g : g_pages) {
        std::vector<std::pair<ActorId, u32>> pages;
        for (const u32 d : g.draws)
            if (d < g_draw_actor.size() && d < g_draw_row.size()) pages.emplace_back(g_draw_actor[d], g_draw_row[d]);
        if (pages.size() == g.draws.size()) add(pages, g.shown, static_cast<u32>(pages.size() - 1), true);
    }
    for (const ui::KioskSpot& k : g_kiosk_spots) {
        std::vector<std::pair<ActorId, u32>> pages;
        for (std::size_t j = 0; j < k.rows.size() && j < k.actors.size(); ++j) pages.emplace_back(k.actors[j], k.rows[j]);
        add(pages, k.shown, k.stock, k.curved);
    }
    return out;
}

std::vector<ScreenPageRef> screen_pages(Shell& s, ActorId actor, u32 row) {
    std::vector<std::pair<ActorId, u32>> pages;
    std::size_t                          first = 0;
    for (const ui::ScreenPageGroup& g : g_pages) {
        const bool mine = std::any_of(g.draws.begin(), g.draws.end(), [&](u32 d) {
            return d < g_draw_actor.size() && g_draw_actor[d] == actor && d < g_draw_row.size() && g_draw_row[d] == row;
        });
        if (!mine) continue;
        for (const u32 d : g.draws)
            if (d < g_draw_actor.size() && d < g_draw_row.size()) pages.emplace_back(g_draw_actor[d], g_draw_row[d]);
        first = pages.empty() ? 0 : pages.size() - 1;
        break;
    }
    if (pages.empty()) {
        for (const ui::KioskSpot& k : g_kiosk_spots) {
            if (!k.page_of(row)) continue;
            for (std::size_t j = 0; j < k.rows.size() && j < k.actors.size(); ++j) pages.emplace_back(k.actors[j], k.rows[j]);
            first = k.stock;
            break;
        }
    }
    return page_refs(s, pages, first);
}

bool refresh_canvases(Shell& s) {
    if (!s.renderer || !g_corpus) return false;
    // The frame of an edit has enough to do; the screens follow in the next one.
    static bool waited = false;
    waited = g_canvases_stale && !waited;
    if (waited) return true;
    const bool rewired = g_canvases_stale;
    if (rewired) wire_canvases(s);
    render::CanvasRaster* raster = render::canvas_raster_of(*s.renderer);
    if (raster == nullptr || !game_ui_on(s) || !raster->work_queued()) return rewired;
    const render::CanvasRasterStats& stats = raster->stats();
    if (stats.canvases_rendered != g_rendered_seen || stats.blocked_frames != g_blocked_seen) g_frames_without_progress = 0;
    else if (stats.frames != g_frames_seen) ++g_frames_without_progress;
    g_rendered_seen = stats.canvases_rendered;
    g_blocked_seen = stats.blocked_frames;
    g_frames_seen = stats.frames;
    return rewired || g_frames_without_progress < kStallFrames;
}

std::optional<WorldCanvasHit> pick_world_canvas(Shell& s, const render::Ray& ray) {
    if (!s.renderer || !g_bound) return std::nullopt;
    const render::CanvasBind* bind = render::canvas_bind_of(*s.renderer);
    if (bind == nullptr) return std::nullopt;
    std::optional<WorldCanvasHit> best;
    for (const render::CanvasWorldQuad& q : bind->world_quads()) {
        if (!q.drawn || q.draw >= g_draw_actor.size()) continue;
        const Vec3 across = render::vec3_sub(q.corners[1], q.corners[0]);
        const Vec3 down = render::vec3_sub(q.corners[3], q.corners[0]);
        const Vec3 normal = render::vec3_cross(across, down);
        const f32  facing = render::vec3_dot(ray.dir, normal);
        if (facing == 0.f) continue;
        const f32 t = render::vec3_dot(render::vec3_sub(q.corners[0], ray.origin), normal) / facing;
        if (!(t > 0.f) || (best && t >= best->distance)) continue;
        const Vec3 at = render::vec3_sub(render::vec3_add(ray.origin, render::vec3_scale(ray.dir, t)), q.corners[0]);
        const f32  u = render::vec3_dot(at, across) / render::vec3_dot(across, across);
        const f32  v = render::vec3_dot(at, down) / render::vec3_dot(down, down);
        if (u < 0.f || u > 1.f || v < 0.f || v > 1.f) continue;
        best = WorldCanvasHit{g_draw_actor[q.draw], t};
    }
    return best;
}

std::optional<Aabb> screen_bounds(Shell& s, std::span<const ActorId> actors) {
    const render::CanvasBind* bind = s.renderer && g_bound ? render::canvas_bind_of(*s.renderer) : nullptr;
    if (bind == nullptr) return std::nullopt;
    std::optional<Aabb> box;
    for (const render::CanvasWorldQuad& q : bind->world_quads()) {
        if (!q.drawn || q.draw >= g_draw_actor.size() || std::ranges::find(actors, g_draw_actor[q.draw]) == actors.end()) continue;
        for (const Vec3& c : q.corners) {
            if (!box) box = Aabb{c, c};
            box->lo = {std::min(box->lo.x, c.x), std::min(box->lo.y, c.y), std::min(box->lo.z, c.z)};
            box->hi = {std::max(box->hi.x, c.x), std::max(box->hi.y, c.y), std::max(box->hi.z, c.z)};
        }
    }
    return box;
}

// The screens that did not come with the game's level, read again when the screens are wired anew.
const std::set<ActorId>& added_screens(Shell& s) {
    static std::set<ActorId>                  added;
    static std::optional<decltype(g_wirings)> read;
    if (read == g_wirings) return added;
    read = g_wirings;
    added.clear();
    for (const ActorId actor : std::set<ActorId>(g_draw_actor.begin(), g_draw_actor.end()))
        if (ui::wears_dropped_picture(s.controller, actor)) added.insert(actor);
    return added;
}

// Picked screens, and faintly every added one: some show nothing outside a match and could not be found again.
void draw_screen_outlines(Shell& s, ImVec2 origin, ImVec2 image) {
    const std::span<const ActorId> picked = s.controller.selection().actors();
    const bool                     faint = (viewport_layers(s) & render::kViewMarkers) != 0;
    const render::CanvasBind*      bind = g_bound && (faint || !picked.empty()) ? render::canvas_bind_of(*s.renderer) : nullptr;
    if (bind == nullptr) return;
    const render::Mat4 view_proj = render::mat4_mul(s.viewport.camera.proj(image.x / image.y), s.viewport.camera.view());
    const std::span<const render::CanvasWorldQuad> quads = bind->world_quads();
    for (std::size_t i = 0; i < quads.size(); ++i) {
        const render::CanvasWorldQuad& q = quads[i];
        if (!q.drawn || q.draw >= g_draw_actor.size()) continue;
        const bool on = std::ranges::find(picked, g_draw_actor[q.draw]) != picked.end();
        if (!on && !(faint && added_screens(s).contains(g_draw_actor[q.draw]))) continue;
        const auto edge = [&](const Vec3& a, const Vec3& b) {
            const std::optional<ImVec2> from = to_screen(view_proj, a, origin, image), to = to_screen(view_proj, b, origin, image);
            if (from && to) ImGui::GetWindowDrawList()->AddLine(*from, *to, on ? tok::accent : IM_COL32(190, 220, 255, 90), on ? 2.f : 1.f);
        };
        edge(q.corners[0], q.corners[1]);
        edge(q.corners[3], q.corners[2]);
        // The planes of a curved screen follow one another; only its two ends have a side line.
        if (i == 0 || quads[i - 1].draw != q.draw) edge(q.corners[0], q.corners[3]);
        if (i + 1 == quads.size() || quads[i + 1].draw != q.draw) edge(q.corners[1], q.corners[2]);
    }
}

std::optional<Vec3> screen_middle(Shell& s, ActorId id) {
    if (!s.renderer || !g_bound) return std::nullopt;
    const render::LiveScene& live = s.renderer->live_scene();
    if (!std::ranges::all_of(live.placements_of(live.actor_index(id)), [&](u32 p) { return live.is_marker(p); })) return std::nullopt;
    ScreenMiddle& known = g_screen_middle;
    if (known.actor != id) known = {.actor = id};
    const model::Actor* actor = model::find_actor(s.controller.document(), id);
    // Between an edit and the next wiring g_bound still has the object at its old place.
    if (g_canvases_stale || known.wiring == g_wirings || actor == nullptr) return known.middle;
    known.wiring = g_wirings;
    std::optional<Aabb> box;
    for (u32 i = 0; i < g_draw_actor.size() && i < g_bound->draws.size(); ++i) {
        if (g_draw_actor[i] != id) continue;
        const std::optional<Aabb> screen = ui::screen_box(*g_bound, i, actor->transform);
        if (!screen) continue;
        if (!box) box = screen;
        box->lo = {std::min(box->lo.x, screen->lo.x), std::min(box->lo.y, screen->lo.y), std::min(box->lo.z, screen->lo.z)};
        box->hi = {std::max(box->hi.x, screen->hi.x), std::max(box->hi.y, screen->hi.y), std::max(box->hi.z, screen->hi.z)};
    }
    if (box) known.middle = Vec3{(box->lo.x + box->hi.x) * 0.5f, (box->lo.y + box->hi.y) * 0.5f, (box->lo.z + box->hi.z) * 0.5f};
    return known.middle;
}

std::optional<Vec3> screen_size(Shell& s, ActorId actor) {
    const render::CanvasBind* bind = s.renderer && g_bound ? render::canvas_bind_of(*s.renderer) : nullptr;
    if (bind == nullptr) return std::nullopt;
    std::vector<const render::CanvasWorldQuad*> strip;   // a curved screen's quads follow one another along its width
    for (const render::CanvasWorldQuad& q : bind->world_quads())
        if (q.draw < g_draw_actor.size() && g_draw_actor[q.draw] == actor && (strip.empty() || q.draw == strip.front()->draw)) strip.push_back(&q);
    if (strip.empty()) return std::nullopt;
    const Vec3 corner = strip.front()->corners[0];
    const Vec3 across = render::vec3_normalize(render::vec3_sub(strip.back()->corners[1], corner));
    const Vec3 down = render::vec3_normalize(render::vec3_sub(strip.front()->corners[3], corner));
    const Vec3 axes[] = {across, down, render::vec3_cross(across, down)};
    f32        lo[3]{}, hi[3]{};
    for (const render::CanvasWorldQuad* q : strip)
        for (const Vec3& c : q->corners)
            for (int axis = 0; axis < 3; ++axis) {
                const f32 at = render::vec3_dot(render::vec3_sub(c, corner), axes[axis]);
                lo[axis] = std::min(lo[axis], at);
                hi[axis] = std::max(hi[axis], at);
            }
    return Vec3{hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]};
}

bool only_marker(const Shell& s, ActorId id) {
    if (!s.renderer) return false;
    const render::LiveScene&   live = s.renderer->live_scene();
    const std::span<const u32> placements = live.placements_of(live.actor_index(id));
    return !placements.empty() && std::ranges::all_of(placements, [&](u32 p) { return live.is_marker(p); });
}

// What hides no screen behind it: a marker's cube while cubes aren't drawn, and glass or a light beam without a screen.
static bool lets_clicks_through(Shell& s, ActorId id) {
    const render::LiveScene&              live = s.renderer->live_scene();
    const std::vector<render::BatchPass>& passes = s.renderer->material_scene().batch_pass;
    const auto see_through = [&](const render::MeshBatch& batch) {
        const auto row = static_cast<std::size_t>(&batch - live.mesh().batches.data());
        return row < passes.size() && codecs::material_type_is_transparent(passes[row].material_type);
    };
    if (only_marker(s, id)) return (s.settings.view_layers & render::kViewMarkerCubes) == 0;
    const std::span<const u32> placements = live.placements_of(live.actor_index(id));
    return !placements.empty() && std::ranges::all_of(placements, [&](u32 p) { return std::ranges::all_of(live.group_batches(p), see_through); })
           && !screen_target(s, id);
}

std::optional<ClickHit> click_hit(Shell& s, f32 x, f32 y) {
    const ViewportView& v = s.viewport;
    const auto passed = [&s](ActorId id) { return pick_blocked(s, id) || gizmo_pick_skipped(id); };
    const auto pick = [&](const std::function<bool(ActorId)>& skip) {
        return ui::pick_hit(*s.renderer, v.camera, x, y, v.texture_width, v.texture_height, skip);
    };
    const std::optional<render::PickHit> nearest = pick(passed);
    // A kiosk's script and its light beam stand in front of its screens: the screen one sees wins.
    const std::optional<render::PickHit> seen = nearest && lets_clicks_through(s, nearest->actor)
                                                    ? pick([&](ActorId id) { return passed(id) || lets_clicks_through(s, id); })
                                                    : nearest;

    const render::Ray ray = render::ray_through_pixel(v.camera, x, y, v.texture_width, v.texture_height);
    const auto        distance = [&ray](const render::PickHit& h) {
        return render::vec3_dot(render::vec3_sub(h.point, ray.origin), ray.dir) / render::vec3_dot(ray.dir, ray.dir);
    };
    if (const std::optional<WorldCanvasHit> quad = pick_world_canvas(s, ray);
        quad && (!seen || quad->distance < distance(*seen)) && !pick_blocked(s, quad->actor)) {   // drawn even while its icon is not
        render::PickHit at;
        at.actor = quad->actor;
        at.distance = quad->distance;
        at.point = render::vec3_add(ray.origin, render::vec3_scale(ray.dir, quad->distance));
        return ClickHit{at, true};
    }
    if (seen && seen->layer == render::LiveScene::kNone && screen_target(s, seen->actor)) return ClickHit{*seen, true};
    if (!nearest) return std::nullopt;
    return ClickHit{*nearest, false};
}

static std::vector<ui::PagePick> group_keys(const ui::ScreenPageGroup& g) {
    std::vector<ui::PagePick> keys;
    for (const u32 d : g.draws) keys.push_back(d < g_draw_pick.size() ? g_draw_pick[d] : ui::PagePick{});
    return keys;
}

void show_screen_page(ActorId actor, u32 row) {
    for (const ui::ScreenPageGroup& g : g_pages)
        for (u32 k = 0; k < g.draws.size(); ++k)
            if (g.draws[k] < g_draw_actor.size() && g_draw_actor[g.draws[k]] == actor && g_draw_row[g.draws[k]] == row) {
                if (k != g.shown) pick_page(group_keys(g), k, static_cast<u32>(g.draws.size() - 1));
                return;
            }
    for (const ui::KioskSpot& spot : g_kiosk_spots) {
        if (!spot.curved) continue;
        const std::optional<u32> page = spot.page_of(row);
        if (!page) continue;
        if (*page != spot.shown) pick_page(spot.picks, *page, spot.stock);
        return;
    }
}

namespace {

// On the stack: the Inspector draws the picker's preview every frame.
struct PageLabel {
    char        text[160];
    const char* c_str() const { return text; }
};

}  // namespace

// A kiosk shows one page at a time. Every page of the screen this actor's page belongs to can be shown here.
static void draw_page_picker(Shell& s, ActorId actor) {
    for (const ui::ScreenPageGroup& g : g_pages) {
        const auto mine = std::find_if(g.draws.begin(), g.draws.end(), [&](u32 d) { return d < g_draw_actor.size() && g_draw_actor[d] == actor; });
        if (mine == g.draws.end()) continue;
        const u32 count = static_cast<u32>(g.draws.size());
        const u32 own = static_cast<u32>(mine - g.draws.begin());
        kit::Text(kit::format("Page %u of %u on this screen; page %u shows in the viewport.", own + 1, count, g.shown + 1));
        const auto page_label = [&](u32 k) {
            const auto  entry = std::ranges::find(g_catalog.level, g_draw_row[g.draws[k]], &ui::ScreenEntry::row);
            const std::string name = entry != g_catalog.level.end() ? screen_name(s, g_draw_actor[g.draws[k]], entry->canvas) : std::string();
            PageLabel   out;
            std::snprintf(out.text, sizeof out.text, "Page %u%s%s%s", k + 1, name.empty() ? "" : ": ", name.c_str(), k + 1 == count ? " (game default)" : "");
            return out;
        };
        std::optional<u32> pick;
        if (kit::BeginCombo(kit::label("Show page"), kit::opt_text(page_label(g.shown).c_str()))) {
            for (u32 k = 0; k < count; ++k)
                if (kit::Selectable(kit::label(page_label(k).c_str()), k == g.shown)) pick = k;
            ImGui::EndCombo();
        }
        if (own != g.shown && kit::Button("Show this page")) pick = own;
        if (pick && *pick != g.shown) pick_page(group_keys(g), *pick, count - 1);
        return;
    }
    for (const ui::KioskSpot& k : g_kiosk_spots) {
        std::optional<u32> mine;
        for (std::size_t d = 0; d < g_draw_actor.size() && !mine; ++d)
            if (g_draw_actor[d] == actor) mine = k.page_of(g_draw_row[d]);
        if (!mine) continue;
        const u32 count = static_cast<u32>(k.actors.size());
        const u32 own = *mine;
        const auto page_label = [&](u32 j) {
            const auto entry = std::find_if(g_catalog.level.begin(), g_catalog.level.end(), [&](const ui::ScreenEntry& e) { return e.row == k.rows[j]; });
            const std::string name = entry != g_catalog.level.end() ? screen_name(s, k.actors[j], entry->canvas) : std::string();
            PageLabel out;
            std::snprintf(out.text, sizeof out.text, "Page %u%s%s", j + 1, name.empty() ? "" : ": ", name.c_str());
            return out;
        };
        if (k.curved) {
            if (count < 2) return;
            kit::Text(kit::format("Kiosk page %u of %u", k.shown + 1, count));
            std::optional<u32> pick;
            if (kit::Button("Previous page")) pick = (k.shown + count - 1) % count;
            ImGui::SameLine();
            if (kit::Button("Next page")) pick = (k.shown + 1) % count;
            if (kit::BeginCombo(kit::label("Show page"), kit::opt_text(page_label(k.shown).c_str()), ImGuiComboFlags_HeightLarge)) {
                for (u32 j = 0; j < count; ++j)
                    if (kit::Selectable(kit::label(page_label(j).c_str()), j == k.shown)) pick = j;
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered()) kit::SetTooltip("Which page the viewport shows. This is not exported: in the game, scripts choose the page.");
            if (own != k.shown && kit::Button("Show this screen's page")) pick = own;
            if (pick && *pick != k.shown) {
                pick_page(k.picks, *pick, k.stock);
                s.controller.select(std::span<const ActorId>(&k.actors[*pick], 1), ui::SelectMode::Replace);
            }
            return;
        }
        kit::TextWrapped(kit::format("Page %u of %u at this kiosk. The game adds the kiosk's screen at runtime, so the viewport has no surface "
                           "for it; each page opens on the Screen card.", own + 1, count));
        if (kit::BeginCombo(kit::label("Open page"), kit::opt_text(page_label(own).c_str()))) {
            for (u32 j = 0; j < count; ++j)
                if (kit::Selectable(kit::label(page_label(j).c_str()), j == own) && j != own)
                    s.controller.select(std::span<const ActorId>(&k.actors[j], 1), ui::SelectMode::Replace);
            ImGui::EndCombo();
        }
        return;
    }
}

bool screen_lacks_pictures(Shell& s, ActorId actor) {
    const auto it = g_actor_canvases.find(actor);
    if (it == g_actor_canvases.end() || !s.renderer) return false;
    render::CanvasRaster* const raster = render::canvas_raster_of(*s.renderer);
    return raster != nullptr && std::ranges::any_of(it->second, [&](const ui::BoundCanvas& b) {
        return raster->status_at(b.index).state == render::CanvasStatus::State::Partial;
    });
}

void draw_canvas_inspector(Shell& s, ActorId actor) {
    const auto it = g_actor_canvases.find(actor);
    if (it == g_actor_canvases.end() || !s.renderer || !g_bound) return;
    render::CanvasRaster* raster = render::canvas_raster_of(*s.renderer);
    if (raster == nullptr) return;
    kit::SubHeading("Screen in the viewport");
    if (!game_ui_on(s)) kit::TextWrapped("Screens are switched off in the View menu (Game UI screens), so they show as dark plates.");
    draw_page_picker(s, actor);
    const std::optional<ScreenTarget> target = screen_target(s, actor);
    if (target && target->shared) {
        kit::TextWrapped(kit::format("This surface shows a copy of the screen on %s. Edits go there and show on every copy.", target->name.c_str()));
        if (kit::Button("Select the screen to edit")) {
            s.controller.select(std::span<const ActorId>(&target->actor, 1), ui::SelectMode::Replace);
            return;
        }
    }
    for (const ui::BoundCanvas& b : it->second) {
        const render::CanvasStatus st = raster->status_at(b.index);
        const std::shared_ptr<const render::CanvasQuads>& quads = b.index < g_bound->canvases.size() ? g_bound->canvases[b.index] : nullptr;
        kit::TextDisabled(kit::format("Screen %s", screen_name(s, {}, b.canvas).c_str()));
        switch (st.state) {
        case render::CanvasStatus::State::Ready:
            kit::Text(kit::format("Drawn on its surface at %u x %u px, from your install's textures and fonts.", st.rt_w, st.rt_h));
            break;
        case render::CanvasStatus::State::Partial: {
            kit::TextColored(to_vec4(tok::warn), "Drawn, but parts are missing from your install.");
            static std::string parts;   // reused: its capacity outlives the frame
            parts.clear();
            if (quads)
                for (const std::string& m : quads->missing) parts.append(parts.empty() ? "" : ", ").append(m);
            if (parts.empty()) kit::TextWrapped("A texture it names could not be loaded; it draws as a magenta checker.");
            else kit::TextWrapped(kit::format("Missing: %s. Missing textures draw as a magenta checker.", parts.c_str()));
            break;
        }
        case render::CanvasStatus::State::Plate:
            kit::TextColored(to_vec4(tok::warn), kit::format("%.*s", static_cast<int>(render::plate_text(st.reason).size()), render::plate_text(st.reason).data()));
            break;
        case render::CanvasStatus::State::Pending: kit::TextDisabled("Rendering..."); break;
        case render::CanvasStatus::State::None: kit::TextDisabled("Not drawn in this view."); break;
        }
    }
    for (const ui::BoundCanvas& b : it->second) {
        const auto entry = std::find_if(g_catalog.level.begin(), g_catalog.level.end(),
                                        [&](const ui::ScreenEntry& e) { return e.actor == actor && e.canvas == b.canvas; });
        const bool own_row = entry != g_catalog.level.end() && entry->row != ui::ScreenEntry::kNoRow;
        if (const ImTextureID image = canvas_thumbnail(s, b.canvas); image != ImTextureID{} && b.index < g_bound->canvases.size()
                                                                   && g_bound->canvases[b.index]) {
            const render::CanvasQuads& q = *g_bound->canvases[b.index];
            const f32 w = std::min(ImGui::GetContentRegionAvail().x, 320.f);
            ImGui::Image(image, ImVec2(w, w * static_cast<f32>(q.height) / static_cast<f32>(std::max(1u, q.width))));
        }
        char open_label[48];
        std::snprintf(open_label, sizeof open_label, it->second.size() > 1 ? "Open in Screens page##%u" : "Open in Screens page",
                      static_cast<unsigned>(b.index));
        if (kit::Button(ui::shown_text(open_label)))
            own_row || !target ? screens_page_open(s, b.canvas, actor, own_row ? entry->row : ui::ScreenEntry::kNoRow)
                               : screens_page_open(s, target->canvas, target->actor, target->row);
        if (ImGui::IsItemHovered()) kit::SetTooltip("Edit this screen at full size, drawn by the game's own renderer.");
    }
    kit::TextDisabled("Scores, names and timers show the screen's own placeholder text; the game fills them in during a match.");
}

}  // namespace echo::shell

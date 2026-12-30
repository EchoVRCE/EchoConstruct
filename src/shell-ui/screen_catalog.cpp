#include <ui/screen_catalog.hpp>
#include <ui/app_jobs.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <set>

#include <echo/distribution/install_detect.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/renderer/affine.hpp>
#include <echo/renderer/canvas_layout.hpp>
#include <ui/screen_model.hpp>
#include <chrono>
#include <future>
#include <echo/document-model/document.hpp>
#include <cstring>
#include <ui/graph_literals.hpp>
#include <echo/scripting/lift_stop.hpp>
#include <ui/screen_edits.hpp>
#include <ui/script_instances.hpp>
#include <ui/stock_lift_service.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/feature_keys.hpp>

namespace echo::ui {

std::vector<u64> level_archive_names(const std::filesystem::path& corpus, std::string_view level) {
    const std::filesystem::path file = corpus / dist::corpus_bucket_name(static_cast<u64>(rad_hash("carchiveresourceWin10"))) /
                                       dist::corpus_file_name(static_cast<u64>(rad_hash(level)));
    std::ifstream in(file, std::ios::binary);
    const std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return archive_resource_names(bytes);
}

namespace {

u32 buttons_of(const CanvasCorpus& corpus, u64 canvas) {
    const auto it = corpus.canvases.find(canvas);
    return it == corpus.canvases.end() ? 0 : pointer_buttons(it->second);
}

bool at_origin(const render::Affine& world) {
    const Vec3 t = render::affine_translation(world);
    return std::abs(t.x) < 0.01f && std::abs(t.y) < 0.01f && std::abs(t.z) < 0.01f;
}

// Whether next to nothing of the canvas is painted in its file: a timer's "0", or a line only its scripts write.
bool nearly_empty(const render::CanvasQuads& canvas) {
    constexpr f32 kPaintedShare = 0.05f;
    f32 painted = 0.f;
    for (const render::gui::GuiQuad& q : canvas.quads) {
        const auto& from = q.corners[0];
        const auto& to = q.corners[2];
        if ((from.color >> 24) != 0) painted += std::abs((to.position[0] - from.position[0]) * (to.position[1] - from.position[1]));
    }
    return painted < kPaintedShare * static_cast<f32>(canvas.width) * static_cast<f32>(canvas.height);
}

constexpr const char* kMenuReason = "An in-game menu screen. An edit to it applies only while this map is played.";
constexpr const char* kMainMenuReason =
    "The main menu loads before any map, so a change to it could not be limited to this map. It can't be edited.";

}  // namespace

std::vector<u64> archive_resource_names(std::span<const u8> archive) {
    std::vector<u64> out;
    u32 dependencies = 0, count = 0;
    if (archive.size() < 8) return out;
    std::memcpy(&dependencies, archive.data(), 4);
    const std::size_t entries_at = 8 + std::size_t{dependencies} * 8;
    if (archive.size() < entries_at) return out;
    std::memcpy(&count, archive.data() + entries_at - 4, 4);
    const std::size_t fit = (archive.size() - entries_at) / 16;
    out.reserve(std::min<std::size_t>(count, fit));
    for (std::size_t i = 0; i < count && i < fit; ++i) {
        u64 name = 0;
        std::memcpy(&name, archive.data() + entries_at + i * 16 + 8, 8);
        out.push_back(name);
    }
    return out;
}

MenuCanvases menu_canvases(const CanvasCorpus& corpus) {
    MenuCanvases out;
    std::set<u64> ingame;
    for (u64 name : level_archive_names(corpus.root, "mnu_master_mp_ingame"))
        if (corpus.canvases.contains(name) && ingame.insert(name).second) out.ingame.push_back(name);
    std::set<u64> main_only;
    for (u64 name : level_archive_names(corpus.root, "mnu_master"))
        if (corpus.canvases.contains(name) && !ingame.contains(name) && main_only.insert(name).second) out.main_only.push_back(name);
    return out;
}

u32 pointer_buttons(const codecs::UiCanvas& canvas) {
    return static_cast<u32>(std::count_if(canvas.behaviours.begin(), canvas.behaviours.end(), [&canvas](const codecs::UiBehaviour& b) {
        return b.type == r15_pointer_interact_type() && b.prim < canvas.prims.size();
    }));
}

ScreenCatalog build_screen_catalog(const CanvasRowSet& rows, const LevelCanvases& bound, std::span<const u32> shown, const CanvasCorpus& corpus,
                                   const MenuCanvases& menus) {
    ScreenCatalog out;
    const render::CanvasSet* set = bound.set.get();
    if (set != nullptr) {
        struct PageOf { u32 group, page; };
        std::vector<std::optional<PageOf>> page_of(set->draws.size());
        for (u32 g = 0; g < bound.pages.size(); ++g)
            for (u32 k = 0; k < bound.pages[g].draws.size(); ++k)
                if (bound.pages[g].draws[k] < page_of.size()) page_of[bound.pages[g].draws[k]] = PageOf{g, k};
        struct SpotPage { u32 page, pages; const KioskSpot* spot; };
        std::map<u32, SpotPage> spot_page;   // by row
        for (const KioskSpot& k : bound.kiosk_spots)
            for (const std::vector<u32>& page : k.page_rows)
                for (const u32 r : page) spot_page[r] = {*k.page_of(r) + 1, static_cast<u32>(k.rows.size()), &k};
        const auto any_shown = [&](std::span<const u32> placements) {
            return std::any_of(placements.begin(), placements.end(), [&](u32 p) { return std::binary_search(shown.begin(), shown.end(), p); });
        };
        for (u32 i = 0; i < set->draws.size() && i < bound.draw_actor.size() && i < bound.draw_row.size(); ++i) {
            const render::CanvasDraw& d = set->draws[i];
            const render::CanvasQuads* quads = d.canvas < set->canvases.size() ? set->canvases[d.canvas].get() : nullptr;
            ScreenEntry e;
            e.actor = bound.draw_actor[i];
            e.row = bound.draw_row[i];
            e.canvas = quads != nullptr ? quads->canvas : 0;
            const CanvasRow* row = e.row < rows.rows.size() ? &rows.rows[e.row] : nullptr;
            if (row != nullptr) e.canvas = row->canvas, e.actor_row = row->row;
            e.buttons = buttons_of(corpus, e.canvas);
            if (d.mode == render::CanvasDrawMode::Free) {
                if (d.placement == render::CanvasDrawPlacement::Docked) {
                    e.where = ScreenWhere::FollowsPlayer;
                    e.reason = "Docked to the player's view: the game shows it on the player's screen, not in the level.";
                } else if (d.placement == render::CanvasDrawPlacement::Unplaced) {
                    e.where = ScreenWhere::Unplaced;
                    e.reason = "It has no place in the level: the game positions it at runtime.";
                } else if (quads != nullptr && quads->header_mode != render::kCanvasModeWorld && quads->header_mode != render::kCanvasModeWorldRt) {
                    e.where = ScreenWhere::NotDrawnMode;
                    e.reason = "Its screen mode (" + std::to_string(quads->header_mode) + ") is one the game doesn't draw in the world.";
                } else if (row != nullptr && row->billboard && at_origin(row->world)) {
                    e.where = ScreenWhere::FollowsPlayer;
                    e.reason = "It turns to face the player and is moved by a script at runtime.";
                } else {
                    e.where = ScreenWhere::Drawn;
                    if (row != nullptr && row->placement == CanvasPlacement::Unplaced) e.reason = std::string(kPlacedByScriptNote);
                }
            } else if (row != nullptr && !row->receiver) {
                e.where = ScreenWhere::NoReceiver;
                e.reason = "No object receives this screen, so the game never shows it.";
            } else if (page_of[i]) {
                const ScreenPageGroup& g = bound.pages[page_of[i]->group];
                e.page = page_of[i]->page + 1;
                e.pages = static_cast<u32>(g.draws.size());
                if (page_of[i]->page != g.shown) {
                    e.where = ScreenWhere::Page;
                    e.reason = "Page " + std::to_string(e.page) + " of " + std::to_string(e.pages) + " on this screen. Pick it to show it in the viewport.";
                } else if (any_shown(g.placements)) {
                    e.where = ScreenWhere::Drawn;
                } else {
                    e.where = ScreenWhere::NotOnMesh;
                    e.reason = "The surface it targets doesn't use the texture it replaces.";
                }
            } else if (const auto spot = spot_page.find(e.row); spot != spot_page.end()) {
                e.page = spot->second.page;
                e.pages = spot->second.pages;
                if (!spot->second.spot->curved && e.pages == 1) {
                    e.where = ScreenWhere::NoTarget;
                    e.reason = "No model in the level uses the texture this screen replaces: the game attaches or spawns that model at runtime, "
                               "so the viewport can't draw it. Open it on the Screen card to see and edit it.";
                } else if (!spot->second.spot->curved) {
                    e.where = ScreenWhere::NoTarget;
                    e.reason = "Page " + std::to_string(e.page) + " of " + std::to_string(e.pages) +
                               " at this kiosk. The game adds the kiosk's screen at runtime, so nothing in the level shows it in the viewport; "
                               "open it on the Screen card to see and edit it.";
                } else if (e.page == spot->second.spot->shown + 1) {
                    e.where = ScreenWhere::Drawn;
                    if (e.pages > 1)
                        e.reason = "Page " + std::to_string(e.page) + " of " + std::to_string(e.pages) +
                                   " at this kiosk, shown in the viewport. " +
                                   (spot->second.spot->stock_known && e.page == spot->second.spot->stock + 1
                                        ? "The game opens this page first."
                                    : spot->second.spot->starts_closed
                                        ? "The game starts with this kiosk's pages closed, and its scripts open them. The viewport shows one so you can edit it."
                                        : "The game's scripts choose the page at runtime.");
                    if (row != nullptr && row->button_face)
                        e.reason += std::string(e.reason.empty() ? "" : " ") +
                                    "This button's model has no surface with the texture the screen replaces, so the viewport "
                                    "shows the screen on a flat stand-in over the button's press area.";
                } else {
                    e.where = ScreenWhere::Page;
                    e.reason = "Page " + std::to_string(e.page) + " of " + std::to_string(e.pages) +
                               " at this kiosk. The game's scripts choose the page at runtime; pick it to show it in the viewport.";
                }
            } else if (d.curve) {
                e.where = ScreenWhere::Drawn;
                e.reason = "Its model holds the texture this screen replaces in a layer the viewport doesn't draw, so the viewport "
                           "shows the screen on a flat stand-in over that part of the model.";
            } else if (d.placements.empty()) {
                e.where = ScreenWhere::NoTarget;
                e.reason = "No surface near it uses the texture it replaces, so it has nowhere to show.";
            } else if (any_shown(d.placements)) {
                e.where = ScreenWhere::Drawn;
            } else {
                e.where = ScreenWhere::NotOnMesh;
                e.reason = "The surface it targets doesn't use the texture it replaces.";
            }
            if (quads == nullptr && d.canvas < set->reasons.size())
                e.reason = std::string(render::plate_text(set->reasons[d.canvas])) + ". The viewport shows a placeholder.";
            else if (e.pages <= 1 && bound.starts_hidden.contains(e.row))   // a kiosk's pages are all off until one opens
                e.in_game = "The game hides this screen at first and shows it later, while you play.";
            if (quads != nullptr && corpus.canvases.contains(e.canvas) && nearly_empty(*quads))   // the map maker fills their own
                e.in_game += std::string(e.in_game.empty() ? "" : " ") + "It looks empty here because the game fills it while you play.";
            if (!e.in_game.empty()) e.reason += (e.reason.empty() ? "" : " ") + e.in_game;
            out.level.push_back(std::move(e));
        }
    }
    for (u64 canvas : menus.ingame)
        out.menus.push_back({canvas, std::nullopt, ScreenEntry::kNoRow, ScreenWhere::MenuLevel, 0, 0, buttons_of(corpus, canvas), true, kMenuReason});
    for (u64 canvas : menus.main_only)
        out.menus.push_back({canvas, std::nullopt, ScreenEntry::kNoRow, ScreenWhere::MainMenu, 0, 0, buttons_of(corpus, canvas), false, kMainMenuReason});
    out.library.reserve(corpus.canvases.size());
    for (const auto& [canvas, decoded] : corpus.canvases)
        out.library.push_back({canvas, std::nullopt, ScreenEntry::kNoRow, ScreenWhere::Library, 0, 0, pointer_buttons(decoded), true, {}});
    return out;
}

const char* screen_where_label(ScreenWhere where) {
    switch (where) {
    case ScreenWhere::Drawn: return "Drawn";
    case ScreenWhere::Page: return "Page";
    case ScreenWhere::Unplaced: return "Unplaced";
    case ScreenWhere::NotDrawnMode: return "Not drawn (mode)";
    case ScreenWhere::NoReceiver: return "No receiver";
    case ScreenWhere::NoTarget: return "No surface";
    case ScreenWhere::NotOnMesh: return "Not on its mesh";
    case ScreenWhere::FollowsPlayer: return "Follows the player";
    case ScreenWhere::MenuLevel: return "In-game menu";
    case ScreenWhere::MainMenu: return "Main menu (locked)";
    case ScreenWhere::Library: return "Library";
    }
    return "?";
}

namespace {

struct LiteralCache {
    std::filesystem::path corpus;
    u64                   lifts{};
    std::vector<u64>      assets;
    bool                  known{};
    std::stop_source                                     stop_reading;
    std::future<std::vector<literals::LiteralPlacement>> reading;
    std::vector<literals::LiteralPlacement>              placements;
};
LiteralCache g_literal;   // main thread only; the worker gets its own copy of the key
std::vector<std::shared_ptr<const script::AuthoredGraph>> g_test_graphs;   // main thread only
std::function<void()> g_worker_probe;   // main thread only

std::vector<literals::LiteralPlacement> read_literal_placements(const std::filesystem::path& corpus, const std::vector<u64>& assets,
                                                                const std::vector<std::shared_ptr<const script::AuthoredGraph>>& test_graphs,
                                                                std::stop_token stop) {
    std::vector<literals::LiteralPlacement> out;
    if (!test_graphs.empty()) {
        for (const auto& graph : test_graphs) {
            const std::vector<literals::LiteralPlacement> found = literals::literal_placements(*graph);
            out.insert(out.end(), found.begin(), found.end());
        }
        return out;
    }
    for (u64 asset : assets) {
        if (stop.stop_requested()) break;
        if (const std::shared_ptr<const script::AuthoredGraph> graph = literals::equivalent_stock_graph(corpus, asset, stop)) {
            const std::vector<literals::LiteralPlacement> found = literals::literal_placements(*graph);
            out.insert(out.end(), found.begin(), found.end());
        }
    }
    return out;
}

// ECHO_LITERAL_NAMER_OFF=1: hexfix_p2_tests' no-namer must-fail. The worker still installs its namer, from no sources.
bool literal_namer_off() {
    std::size_t off = 0;
    return getenv_s(&off, nullptr, 0, "ECHO_LITERAL_NAMER_OFF") == 0 && off != 0;
}

// The placements for this key, or nullptr while the worker reads them. A read that lifted scripts moves the lift
// generation, so it is read once more; the second read lifts nothing.
const std::vector<literals::LiteralPlacement>* literal_placements_for(const std::filesystem::path& corpus, ScriptAssets& script_assets) {
    std::vector<u64> assets = script_assets.get();
    std::sort(assets.begin(), assets.end());
    LiteralCache& c = g_literal;
    if (c.reading.valid()) {
        if (c.reading.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return nullptr;
        c.placements = c.reading.get();
        c.known = true;
    }
    const u64 lifts = stock_lift_generation();
    if (c.known && c.corpus == corpus && c.lifts == lifts && c.assets == assets) return &c.placements;
    c.corpus = corpus;
    c.lifts = lifts;
    c.assets = assets;
    c.known = false;
    foundation::IdNamerSources names = literal_namer_off() ? foundation::IdNamerSources{} : script_assets.names();
    c.reading = ui::app_async([corpus, assets = std::move(assets), graphs = g_test_graphs, probe = g_worker_probe,
                                                document = std::move(names.document), game = std::move(names.game),
                                                stop = c.stop_reading.get_token()] {
        const foundation::ScopedIdNamer namer(document, game);
        const script::ScopedLiftStop stoppable(ui::app_closing);
        if (probe) probe();
        return read_literal_placements(corpus, assets, graphs, stop);
    });
    return nullptr;
}

Trs identity_trs() {
    Trs t;
    t.rot.x = t.rot.y = t.rot.z = 0.f;
    t.rot.w = 1.f;
    return t;
}

}  // namespace

// g_literal is a namespace-scope static, so it is destroyed after the function-local statics a read uses (the lift
// caches, the census, the node catalog). A read still running at exit would use them after they are gone.
void shutdown_screen_literals() {
    g_literal.stop_reading.request_stop();
    if (g_literal.reading.valid()) g_literal.reading.wait();
    g_literal = LiteralCache{};
}

void set_literal_graphs_for_test(std::vector<std::shared_ptr<const script::AuthoredGraph>> graphs) {
    if (g_literal.reading.valid()) g_literal.reading.wait();
    g_literal = LiteralCache{};
    g_test_graphs = std::move(graphs);
}

void set_literal_worker_probe_for_test(std::function<void()> probe) {
    if (g_literal.reading.valid()) g_literal.reading.wait();
    g_literal = LiteralCache{};
    g_worker_probe = std::move(probe);
}

const std::vector<u64>& ScriptAssets::get() {
    if (!assets_) assets_ = script::script_assets_in(doc_);
    return *assets_;
}

std::optional<LiteralScreenPlace> literal_screen_place(const model::Document& doc, const std::filesystem::path& corpus, ActorId actor, bool offered,
                                                       LaunchNames names) {
    ScriptAssets assets(doc, std::move(names));
    return literal_screen_place(assets, corpus, actor, offered);
}

std::optional<LiteralScreenPlace> literal_screen_place(ScriptAssets& assets, const std::filesystem::path& corpus, ActorId actor, bool offered) {
    const model::Document& doc  = assets.doc();
    const model::Actor*    self = model::find_actor(doc, actor);
    if (self == nullptr || corpus.empty()) return std::nullopt;
    const std::vector<literals::LiteralPlacement>* all = literal_placements_for(corpus, assets);
    if (all == nullptr) return LiteralScreenPlace{ScriptPlace::Reading, 0, {}, "Reading this level's scripts for where they place it."};
    const u64 name = static_cast<u64>(self->nodeid);
    const auto p = std::find_if(all->begin(), all->end(), [&](const literals::LiteralPlacement& l) { return l.child == name; });
    if (p == all->end()) return std::nullopt;

    const screen_edits::Mutant mutant = screen_edits::mutant_for_test();
    const bool on_player = p->parent == static_cast<u64>(rad_hash("Player"));
    if (on_player && mutant != screen_edits::Mutant::RuntimeAsLiteral) {
        return LiteralScreenPlace{ScriptPlace::FollowsPlayer, p->parent, {},
                                  "Its start-up script attaches it to the player, so the game moves it at runtime. It is drawn where the file leaves it."};
    }
    if (!offered && mutant != screen_edits::Mutant::LiteralGateIgnored) {
        return LiteralScreenPlace{ScriptPlace::GateOff, p->parent, {},
                                  "Its start-up script places it by fixed values, but drawing it there has not been checked in game yet. "
                                  "It is drawn where the file leaves it."};
    }
    render::Affine parent_world = render::affine_from_trs(identity_trs());
    if (p->parent != 0 && !on_player) {
        const auto host = std::find_if(doc.actors.begin(), doc.actors.end(), [&](const model::Actor& a) { return static_cast<u64>(a.nodeid) == p->parent; });
        if (host == doc.actors.end()) {
            return LiteralScreenPlace{ScriptPlace::ParentMissing, p->parent, {}, "Its script's parent is not in this map, so it is drawn where the file leaves it."};
        }
        parent_world = render::affine_from_trs(host->transform);
    }
    Trs local = identity_trs();
    local.pos = p->local_position;
    if (p->local_rotation) local.rot = *p->local_rotation;
    return LiteralScreenPlace{ScriptPlace::Placed, p->parent, render::affine_mul(parent_world, render::affine_from_trs(local)), std::string(kPlacedByScriptNote)};
}

namespace {

// What the binds asked since the last script_places_moved report, so an answer that arrives later redraws them.
struct PlacedOn {
    ActorId                         host{};
    decltype(model::Actor::transform) at{};   // the host's transform when its screen was drawn
    ActorId                         screen{};
};
struct ScriptPlaceAsks {
    std::set<ActorId>     actors;
    std::vector<PlacedOn> hosts;
    bool              reading{};
    bool              offered{};
    u64               lifts{};
};
ScriptPlaceAsks g_asked;   // main thread only

bool literal_offered() { return evidence::feature_offered(feature_keys::kScreensLiteralPlacement); }

}  // namespace

void place_by_script(ScriptAssets& assets, const std::filesystem::path& corpus, ActorId actor, render::CanvasDraw& draw) {
    if (draw.mode != render::CanvasDrawMode::Free || draw.placement != render::CanvasDrawPlacement::Unplaced) return;
    ScriptPlaceAsks& asked = g_asked;
    asked.actors.insert(actor);
    asked.offered = literal_offered();
    asked.lifts = stock_lift_generation();
    const std::optional<LiteralScreenPlace> place = literal_screen_place(assets, corpus, actor, asked.offered);
    // Kept until script_places_moved reports it: a later bind can see the read already done.
    asked.reading = asked.reading || (place && place->state == ScriptPlace::Reading);
    if (!place || place->state != ScriptPlace::Placed) return;
    draw.placement = render::CanvasDrawPlacement::World;
    draw.world = render::mat4_from_affine(place->world);
    if (place->parent == 0) return;
    const std::vector<model::Actor>& actors = assets.doc().actors;
    const auto host = std::find_if(actors.begin(), actors.end(), [&](const model::Actor& a) { return static_cast<u64>(a.nodeid) == place->parent; });
    if (host == actors.end()) return;
    std::erase_if(asked.hosts, [&](const PlacedOn& p) { return p.screen == actor; });
    asked.hosts.push_back({host->id, host->transform, actor});
}

std::vector<ActorId> script_places_moved(const model::Document& doc) {
    ScriptPlaceAsks& asked = g_asked;
    if (asked.actors.empty() || screen_edits::mutant_for_test() == screen_edits::Mutant::LiteralNotRedrawn) return {};
    // Another caller may have taken the read's result already; it has arrived once nothing is still being read.
    const bool still_reading = g_literal.reading.valid() && g_literal.reading.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
    const bool arrived = asked.reading && !still_reading;
    if (arrived || asked.offered != literal_offered() || asked.lifts != stock_lift_generation()) {
        std::vector<ActorId> moved(asked.actors.begin(), asked.actors.end());
        asked = {};
        return moved;
    }
    if (screen_edits::mutant_for_test() == screen_edits::Mutant::HostMoveIgnored) return {};
    std::vector<ActorId> moved;
    std::erase_if(asked.hosts, [&](const PlacedOn& p) {
        const model::Actor* host = model::find_actor(doc, p.host);
        if (host != nullptr && std::memcmp(&host->transform, &p.at, sizeof p.at) == 0) return false;
        moved.push_back(p.screen);
        return true;
    });
    return moved;
}

}  // namespace echo::ui

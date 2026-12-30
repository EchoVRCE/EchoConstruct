#pragma once
// UI_GIZMOS U4 (design §8.6): the level's canvases as the renderer takes them. The viewport (canvas_wiring.cpp)
// and the probe capture (probe_bake.cpp) both bind through here, so a probe sees the screens the viewport shows.

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include <echo/codecs/tt_font.hpp>
#include <echo/codecs/ui_canvas.hpp>
#include <echo/document-model/document.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/renderer/canvas_raster.hpp>
#include <echo/renderer/preview.hpp>
#include <ui/canvas_layouts.hpp>
#include <ui/canvas_rows.hpp>
#include <ui/mesh_source.hpp>

namespace echo::ui {

// The corpus first, then a sibling extract that ships the glyph atlases (the GPU-stream extract).
class ChainedTextures final : public render::TextureProvider {
public:
    ChainedTextures(const std::filesystem::path& corpus, const std::filesystem::path& second);
    bool fetch(Symbol64 asset, render::TextureBlobs& out) override;
    bool fetch_packfile(Symbol64 asset, std::vector<u8>& out) override;
    // The map whose own pictures are served ahead of the game's; it must outlive the frames drawn with it.
    void follow(const model::Document& document) { document_ = &document; }

private:
    CorpusTextureProvider  a_, b_;
    const model::Document* document_{};
};

// Decoded once per corpus: every canvas, every font, the GUI shader files. Layouts are cached per canvas and
// redone only when that canvas's edits change. The raster keeps pointers into it: outlive the renderer.
struct CanvasCorpus {
    std::filesystem::path                        root;
    std::map<u64, std::filesystem::path>         canvas_files;
    std::map<u64, codecs::UiCanvas>              canvases;
    std::map<u64, codecs::TtFont>                fonts;
    std::map<u64, std::filesystem::path>         shaders;
    std::unique_ptr<ChainedTextures>             textures;
    std::vector<u8>                              ui_font;
    std::unique_ptr<CanvasLayoutCache>           layouts;

    explicit CanvasCorpus(const std::filesystem::path& corpus);
    render::CanvasRasterSources sources();
};

struct BoundCanvas { u32 index; u64 canvas; };   // an index into the bound set's canvases

// A page is picked by its row: the actor and the row's ordinal among that actor's canvas rows (kNoRow for a
// CSharedCanvasUICR draw). One actor may carry several pages of the same screen.
using PagePick = std::pair<ActorId, u32>;

// Override draws that land on the same receiver placements with the same texture: the pages of one screen. The
// game shows one at a time; with no pick the last row wins, as the game's later TextureOverride call does.
struct ScreenPageGroup {
    u64              texture{};
    std::vector<u32> placements;
    std::vector<u32> draws;      // set draws, in row order
    u32              shown{};    // index into draws
};

// An Override row whose receiver draws no model: a lobby kiosk page. It shows on the nearest scene placement whose
// material samples its texture (design §12.10, rule 3).
struct KioskTarget {
    u32 row{};
    u32 placement{};
    f32 distance{};
};

// One kiosk: the pages of which it shows one at a time. The level's CR15UIPage2CR components say which screens make a
// page and which pages belong together. A row none of them names is grouped by spot: rows replacing one texture whose
// actors stand within 5 cm are one page each.
// On mpl_lobby_b2 the game adds these kiosks' screen models at runtime, so the level holds no surface for them; the
// pages are still listed and opened one by one on the Screen card.
// A spot whose pages carry a CR15PointerMeshCR is `curved`: each page has its own strip at its actor, and the one
// at `shown` is drawn. The game's scripts choose the page at runtime; with no pick the page at `stock` shows.
struct KioskSpot {
    u64                  texture{};
    Vec3                 at{};
    std::vector<u32>     rows;     // CanvasRowSet rows, by page: the page's own screen, the one fewest other pages show
    std::vector<ActorId> actors;   // parallel to rows
    bool                 curved{};
    u32                  shown{};  // index into rows; curved spots only
    u32                  stock{};  // the page shown with no pick
    bool                 stock_known{};   // the game's own script opens `stock` first; else it is a stand-in
    bool                 starts_closed{}; // the page the game opens first shows none of these: they all start hidden
    std::vector<std::vector<u32>> page_rows;   // parallel to rows: every row the page shows, its own included
    std::vector<PagePick>         picks;       // parallel to rows: what picks the page

    // The page to show for a row: the shown one when it holds the row, else the first that does.
    std::optional<u32> page_of(u32 row) const;
};

struct LevelCanvases {
    static constexpr u32 kNoRow = 0xFFFFFFFFu;
    std::shared_ptr<const render::CanvasSet>    set;
    std::map<ActorId, std::vector<BoundCanvas>> by_actor;   // each actor's canvases, for the inspector
    std::vector<ActorId>                        draw_actor; // per set draw: the actor carrying its row
    std::vector<u32>                            draw_row;   // per set draw: its CanvasRowSet row; kNoRow for a shared row
    std::vector<u32>                            draw_source; // per set draw: the row whose canvas it shows, a shared row's source included
    std::vector<PagePick>                       draw_pick;  // per set draw: the key that picks it as a page
    std::set<u32>                               starts_hidden;   // CanvasRowSet rows the game's scripts hide at the start
    std::vector<ScreenPageGroup>                pages;      // groups of two or more draws only
    std::vector<KioskTarget>                    kiosk_targets;
    u32                                         kiosk_unmatched{};   // rows with no textured placement in reach
    u32                                         kiosk_curved{};      // rows drawn on their own CR15PointerMeshCR strip
    std::vector<KioskSpot>                      kiosk_spots;         // those rows, by spot
    Status                                      status;     // set_canvases' verdict
};

// How far a kiosk page's actor may sit from the screen placement it shows on. Measured on mpl_lobby_b2.
inline constexpr f32 kKioskReach = 3.0f;

// The name sources a worker installs as its first statement (ScopedIdNamer): the document's snapshot_id_names
// plus game_name_source. Called on the main thread, and only when a worker is launched, never per draw.
using LaunchNames = std::function<foundation::IdNamerSources()>;

// Lays out the Document's canvas rows, hands the set to the renderer's raster and bind, and tells it which
// receivers really show their canvas. The raster's sources must already be set from `corpus`. `names` names
// the script reads place_by_script launches. A page group with
// a draw whose key is in `page_picks` shows that page (the last such) instead of the stock one. An Override row
// whose actor carries a `meshes` row for its texture is drawn on that strip (KIOSK_ATTACH §4). `pages` groups those
// strips into kiosks and pages (kiosk_pages).
LevelCanvases bind_level_canvases(render::PreviewRenderer& renderer, const model::Document& doc, CanvasCorpus& corpus,
                                  LaunchNames names, const std::set<PagePick>& page_picks = {}, std::span<const PointerMeshRow> meshes = {},
                                  std::span<const KioskPageRow> pages = {});

// Around a screen that stands in the world, along `object`'s own axes from its origin, in metres whatever the object's
// scale. nullopt while its size isn't known, and for one that turns to the camera or keeps its size in the picture.
std::optional<Aabb> screen_box(const render::CanvasSet&, u32 draw, const Trs& object);

}  // namespace echo::ui

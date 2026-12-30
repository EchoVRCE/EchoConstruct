#pragma once
// UI_GIZMOS U0 (§8.1, frozen §3.3): the level's CCanvasUICR rows read from the Document. Each row gets its
// mode, its placement class (from the parent chain and the pose, never a per-map rule), its TextureOverride
// receiver, its resolved transform and its duplicate. No ImGui, no renderer state.

#include <functional>
#include <optional>
#include <string_view>
#include <vector>

#include <echo/document-model/carried.hpp>
#include <echo/renderer/affine.hpp>
#include <echo_contracts.hpp>

namespace echo::ui {

enum class CanvasMode : u8 { Override, Free };
enum class CanvasPlacement : u8 { World, Docked, Unplaced };   // Free rows only (§8.1); Override rows read World

// A button's stand-in screen surface: the face of its CR15ButtonInteract trigger volume that looks against
// the push direction, in the actor's frame (columns: across the face, up it, out of it, its centre).
struct ButtonFace {
    f32            width{}, height{};
    render::Affine local;
};

struct CanvasRow {
    static constexpr u32 kNone = 0xFFFFFFFFu;
    ActorId actor;
    u32     row;                          // the row's ordinal among its actor's CCanvasUICR rows, canonical order
    u64     canvas;                       // uiasset; 0 when unset
    CanvasMode      mode;
    CanvasPlacement placement;
    std::optional<ActorId> receiver;      // Override: the actor whose CTextureOverride receives the RT
    std::vector<u32>       placements;    // Override: indices into the actor's components of the target model
                                          // components (`model`, else every model component); empty -> Issue
    u64           texture;                // Override: replaced texture symbol; 0 when unset
    render::Affine world;                 // Free: resolved transform (§8.1)
    f32  pixels, scale_min, scale_max;    // raw row values; their meaning is [I] (Q1)
    bool billboard;                       // actor carries CBillboardCR
    u32  duplicate_of{kNone};             // same (actor, canvas, transform) as an earlier row -> drawn once
    std::optional<ButtonFace> button_face; // Override on a button actor: its stand-in surface
    u64  component{};                     // the CCanvasUICR component's name
};

// A CSharedCanvasUICR row: it shows `source`'s canvas RT on this actor's model.
struct SharedCanvasRow {
    ActorId                actor;
    std::optional<ActorId> source;        // the canvasuiactor; nullopt when no actor of the level has that nodeid
    u64                    source_component;   // canvasui: the source actor's CCanvasUICR component name
    std::optional<u32>     source_row;    // index into CanvasRowSet::rows of that component, when it exists
    u64                    texture;       // texture the RT replaces on this actor's model; 0: the source canvas's
};

struct CanvasRowSet {
    std::vector<CanvasRow>  rows;
    std::vector<u64>        distinct;     // distinct canvases, World+Override first
    std::vector<Diagnostic> issues;       // game wording where the game has one
    std::vector<SharedCanvasRow> shared;
    u32 receivers_without_canvas{};       // actors with a CTextureOverride row but no override canvas row (census)
};

using CanvasAssetExists = std::function<bool(u64 canvas)>;   // true when the corpus holds that canvas resource
struct CanvasRowsInputs {
    CanvasAssetExists exists;                 // unset: CANVAS.MISSING is not judged
    std::vector<u64>  view_docking_actors;    // nodeids carrying a view-docking component the Document does not
                                              // model (a carried table); see carried_view_docking_actors
};

CanvasRowSet canvas_rows(const model::Document&);
CanvasRowSet canvas_rows(const model::Document&, const CanvasRowsInputs&);

// The actor nodeids of every carried table whose type begins with a kViewDockingStems stem. `read` fetches a
// carried file's bytes; a flat component table keeps its size at +8, its row count at +40 and its rows from +56,
// each row's actor nodeid at +8 [I: the layout every flat CR table in the corpus shares].
using CarriedRead = std::function<bool(const model::CarriedFile&, std::vector<u8>&)>;
std::vector<u64> carried_view_docking_actors(const model::CarriedSet&, const CarriedRead& read);

// A CR15PointerMeshCR row: the curved strip the game builds at runtime to show a canvas (CR15PointerMeshCS
// init and build). The Win10 row is 80 B. The document holds the rows; a map saved before the
// type had a layout still carries its level's as a file.
struct PointerMeshRow {
    u64 actor{};           // +8 nodeid
    f32 width{};           // +32 m
    f32 height{};          // +36 m
    f32 angle_deg{};       // +40 the arc
    u32 planes{};          // +44
    f32 pivot[2]{};        // +52 a uv point placed at the actor's origin
    u64 texture{};         // +72 overridetexture: the CTextureOverrideCR the canvas RT replaces
};
std::vector<PointerMeshRow> carried_pointer_meshes(const model::CarriedSet&, const CarriedRead& read);
std::vector<PointerMeshRow> pointer_meshes(const model::Document&);

// A CR15UIPage2CR component: one page of a kiosk. Actors are nodeids. The page heads a group when it lists
// `exclusive` pages: one page of the group shows at a time, the head included (it often has no panel: the group is off).
// Showing a page also shows each page of `opens` in that page's own group.
struct KioskPageRow {
    u64              actor{};
    std::vector<u64> panels;      // the actors whose screens it shows
    std::vector<u64> exclusive;
    std::vector<u64> opens;
    bool             opens_itself{};   // its own script shows it when the level starts
};
std::vector<KioskPageRow> kiosk_pages(const model::Document&);   // in document order

inline constexpr std::string_view kViewDockingStems[] = { "CR15DockToView", "CR15NetSpectatorCamera" };   // the one list (§8.1)

}  // namespace echo::ui

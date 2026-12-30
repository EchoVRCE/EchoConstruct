#pragma once
// F3: the viewport's collision overlay, slab picking, slab handles and placing a smoothing shape. Kept free of ImGui so
// the click, drag and menu paths run headless in tests; the app only projects and draws.
#include <echo_contracts.hpp>

#include <array>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include <echo/assembler/collision_stage.hpp>
#include <echo/codecs/collision_slabs.hpp>
#include <echo/renderer/mesh_scene.hpp>
#include <echo/renderer/preview.hpp>
#include <ui/controller.hpp>
#include <ui/handle_math.hpp>

namespace echo::ui {

class EditorController;

enum class OverlayTint : u8 { Collision, Slab, Edited, Placed, Selected, AxisX, AxisY, AxisZ };
struct OverlayLine { Vec3 a; Vec3 b; OverlayTint tint; };

// A stock slab at least this share of whose area lies within kOwnTolerance of a drawn triangle mirrors visible
// geometry: the view draws it as plain collision and does not offer it as a slab. The rest are the invisible slabs.
inline constexpr f32 kVisibleSlabShare = 0.5f;

// A change to what is drawn alone (a drag previews in the live scene; the document stays) is built once it has held
// this long, or at once when the document changes or a query needs it, never on every frame of the gesture.
inline constexpr std::chrono::milliseconds kDrawnSettle{200};

// Every triangle the preview draws for `mesh`, in world space: each batch at each of its instances. Skinned rows are
// posed per frame and left out.
std::vector<codecs::Triangle> render_surface(const render::MeshScene& mesh);

// The level's collision as read from its bodies: the decode (`cached` when the controller holds one) and the
// smoothing records the Document carries. Safe on a worker.
struct CollisionRead {
    std::shared_ptr<const EditorController::CollisionDecode> decode;
    std::vector<codecs::SmoothingCollision>                  records;
};
CollisionRead read_collision(const EditorController::CollisionBodies&, std::shared_ptr<const EditorController::CollisionDecode> cached);
CollisionRead read_collision(const model::OpaqueBody& bvh, const model::OpaqueBody& physics,
                             std::shared_ptr<const EditorController::CollisionDecode> cached);
// The triangles the solver gets: the overlay's geometry without its tints.
std::vector<codecs::Triangle> collision_surface(const CollisionRead&);

// The deleted and replaced backdrop pieces' world triangles, as the export hands them to the collision stage.
std::vector<codecs::Triangle> removed_backdrop_triangles(const std::filesystem::path& corpus, const std::string& level,
                                                         const model::Document&);
// What the export ships for the level's collision (echo::shipped_collision with the export's removed backdrop). The
// collision view and the agent's collision index draw and query this, not the stock files. Safe on a worker.
ShippedCollision read_shipped_collision(const EditorController::ShippedCollisionInput&);
// read_shipped_collision for `c`'s current state, computed once per state on a worker and shared by every caller (the
// collision view and the agent's collision index ask for the same state at once). `input` is called for the Document
// copy only when no computation for the state is held; a computation that threw is started again. UI thread.
std::shared_future<std::shared_ptr<const ShippedCollision>> shared_shipped_collision(
    const EditorController& c, const std::function<std::optional<EditorController::ShippedCollisionInput>()>& input);
// How a collision answer was built when it is not the export's own: empty for the export, else why the stock files.
std::string stock_basis(const ShippedCollision&);

// One selectable piece of smoothing collision: a stock slab (moved or not) or a placed box or panel.
struct OverlayItem {
    u64                           key{};
    codecs::SmoothingKind         kind{codecs::SmoothingKind::Slab};
    bool                          edited{};
    Obb                           box;
    std::vector<codecs::Triangle> triangles;   // where it stands now
    codecs::BodyFilter            filter;
};

// One landed build, immutable: safe to read on any thread.
struct CollisionLanded {
    std::shared_ptr<const std::vector<OverlayItem>>          items;    // sorted by key, as items()
    std::shared_ptr<const EditorController::CollisionDecode> decode;   // the slabs "Collision slab N" counts in
};
struct CollisionWait;
struct CollisionPoll;

// The View > Collision geometry, built on a worker so the UI never waits on the level's collision decode: the exact
// solver triangles of the stock level, with each slab and placed shape where its record now puts it.
class CollisionOverlay {
public:
    CollisionOverlay();
    ~CollisionOverlay();   // waits for a running build
    CollisionOverlay(const CollisionOverlay&) = delete;
    CollisionOverlay& operator=(const CollisionOverlay&) = delete;

    // Adopts a finished build, then starts one when the document or the level's collision changed since the last, or
    // when the drawn surface changed and has held for kDrawnSettle; never waits. Until the first build lands, items()
    // is empty and view() is null.
    void refresh(EditorController&);
    // What the preview draws (render_surface), to tell invisible slabs from collision lying on visible surfaces.
    // Null treats every slab as invisible. A different surface starts a new build.
    void set_render_surface(std::shared_ptr<const std::vector<codecs::Triangle>> surface);
    // set_render_surface from what `mesh` draws, followed on every change: a moved, turned or scaled instance is placed
    // again alone and shares every other instance's triangles with the surface before, so a drag frame copies only what
    // it moved. The next build measures again only the slabs near what it left or reached, and reuses what the export
    // ships while the document stays. `geometry_serial` is LiveScene::geometry_serial, so the same batches over new
    // vertices are never taken for a move.
    void follow_render_mesh(const render::MeshScene& mesh, u64 geometry_serial);
    // Whether items() came from the current document, edits, collision and drawn surface.
    bool items_current(const EditorController&) const;
    // Blocks until items() are current, building them if no build of the current state is running. Returns empty
    // then, or why the current state's build failed (tried twice); items() stay the last landed build's.
    std::string bring_current(EditorController&);
    // A find's look at the listing (OWNERFIX6 2.1): a landed build no older than the find's first poll, else the build
    // to wait for off the UI thread, else why the current state's build failed twice. UI thread.
    CollisionPoll poll_current(EditorController&, CollisionWait&);
    // Why the last build failed; empty once one lands. A failed state is not built again until it changes.
    const std::string& build_error() const noexcept { return error_; }
    struct SlabCounts {
        u32 invisible{};   // offered as slabs
        u32 visible{};     // lying on drawn surfaces, drawn as plain collision
    };
    SlabCounts slab_counts() const noexcept { return counts_; }
    void wait(EditorController&);   // blocks until the running build lands, and adopts it
    bool building() const noexcept { return job_.valid(); }
    std::shared_ptr<const render::CollisionView> view() const noexcept { return view_; }
    u64                          view_revision() const noexcept { return view_revision_; }   // bumps per landed build
    std::span<const OverlayItem> items() const noexcept { return items_ ? std::span<const OverlayItem>(*items_) : std::span<const OverlayItem>(); }
    // Slabs that build left out of items() because their record was deleted then; an undo brings them back.
    std::span<const u64>         withheld() const noexcept { return withheld_; }
    const OverlayItem*           item(u64 key) const;
    std::optional<u64>           pick(const inspect::Ray&) const;   // the nearest item the ray crosses
    u32                          build_count() const noexcept { return builds_; }   // builds started
    // Empty when the view draws what the export ships; else why it draws the stock collision instead.
    const std::string&           basis() const noexcept { return basis_; }
    // Per stock slab of the last build, its share on drawn surfaces; empty when that build had no collision.
    std::span<const f32>         slab_cover() const noexcept { return cover_ ? std::span<const f32>(*cover_) : std::span<const f32>(); }

    // View > Grabbable surfaces: every triangle tinted by codecs::grab_class of its body's words, in place of the
    // slab and plain tints. Toggling it starts one build; the tints are not recomputed per frame.
    void set_grab_view(bool on) noexcept { grab_view_ = on; }
    bool grab_view() const noexcept { return grab_view_; }
    struct GrabCounts {
        u64 grabbable{}, push_only{}, pass_through{};   // triangles of the landed view
        friend bool operator==(const GrabCounts&, const GrabCounts&) = default;
    };
    GrabCounts grab_counts() const noexcept { return grab_counts_; }

    struct Key {
        u64         generation{};
        u64         collision_revision{};
        const void* source{};
        u64         surface{};   // surface_serial_: an address could be a freed surface's, reused
        u64         edits{};
        bool        grab{};
        friend bool operator==(const Key&, const Key&) = default;
    };
    struct Built;
    struct Drawn;
    struct Shipped;
    struct CoverSignature;   // what a laid-out surface's triangles follow from: its geometry and every block's shape
    struct CoverEntry {
        std::shared_ptr<const EditorController::CollisionDecode> decode;
        std::shared_ptr<const CoverSignature>                    signature;
        std::shared_ptr<const std::vector<f32>>                  cover;
    };

private:
    struct Replaced;
    Key  key_of(const EditorController&) const;
    void update(EditorController&, bool hold_while_drawn_moves);
    bool drawn_moving(const EditorController&) const;
    void launch(EditorController&);
    void take(EditorController&);   // the finished job: adopted, or its failure kept
    void adopt(EditorController&, std::shared_ptr<Built>);
    void free_later(Replaced&&);
    std::shared_ptr<const CollisionLanded> accepted(const EditorController&, const CollisionWait&) const;
    std::shared_future<void>               running_for(const EditorController&);

    std::future<std::shared_ptr<Built>>          job_;
    std::shared_future<void>                     job_done_;   // resolves as the running job's body exits
    bool                                         built_{};
    Key                                          key_;   // of the last build started
    std::optional<Key>                           landed_;   // of the build items() came from
    u32                                          builds_{};
    u64                                          view_revision_{};
    std::shared_ptr<const std::vector<OverlayItem>> items_;
    std::shared_ptr<const CollisionLanded>       landed_listing_;   // items_ with their decode, for poll_current
    // of6-wait-requested-key only: finds waiting for a build of a key to land.
    std::vector<std::pair<Key, std::shared_ptr<std::promise<void>>>> tickets_;
    std::vector<u64>                             withheld_;
    std::shared_ptr<const render::CollisionView> view_;
    std::shared_ptr<const Drawn>                 surface_;
    u64                                          surface_serial_{};   // bumps whenever surface_ changes
    std::chrono::steady_clock::time_point        surface_changed_{};
    // The last build's slab cover and what it was computed from, held so a pointer match is never a reused address.
    std::shared_ptr<const std::vector<f32>>                  cover_;
    std::shared_ptr<const EditorController::CollisionDecode> cover_decode_;
    std::shared_ptr<const Drawn>                             cover_surface_;
    // The last builds' covers, newest last, for an undo or redo back to a surface measured before. One document's.
    std::vector<CoverEntry>                                  cover_ring_;
    u64                                                      cover_ring_generation_{};
    // What the export ships, for shipped_key_ (key_ without the surface): a drawn-surface change alone reuses it.
    std::shared_ptr<const Shipped>                           shipped_;
    std::shared_ptr<const CollisionRead>                     read_;   // also for shipped_key_
    Key                                                      shipped_key_;
    // The last launch's copy of the Document, written over by the next once its job lets go of it.
    EditorController::DocumentSnapshot           snapshot_;
    std::optional<Key>                           failed_;   // the key whose build threw
    std::string                                  error_;
    SlabCounts                                   counts_;
    std::string                                  basis_;
    std::vector<std::future<void>>               freeing_;   // what landed builds replaced, freed off the UI thread
    bool                                         grab_view_{};
    GrabCounts                                   grab_counts_;
};

// A find's state across polls; owned by the waiting worker, passed in by reference on each poll.
struct CollisionWait {
    std::optional<CollisionOverlay::Key> since;   // key_of(c) at the first poll
    bool                                 retried = false;
};
struct CollisionPoll {
    std::shared_ptr<const CollisionLanded> landed;   // set: answer with this
    std::shared_future<void>               running;  // else if valid: resolves when the build now running ends
    std::string                            error;    // else: the current state's build failed twice
};

// The one overlay the collision view draws and the agent's `collision` kind lists, so both offer the same pieces.
CollisionOverlay& level_collision_overlay();

struct SlabHandleInput {
    inspect::Ray ray{};
    bool    has_ray{};
    bool    pressed{};   // the left press was granted to the handles this frame
    bool    down{};
    bool    escape{};
    f32     metres_per_pixel{};   // per metre of distance from the eye
    f32     grid{};
    f32     angle_deg{};
};

// The selected item's box handles: the centre moves it, a face dot resizes it, a ring turns it. A release commits
// one undo entry through set_smoothing_box; Esc, a document change or losing the item mid-drag cancels.
class SlabHandles {
public:
    void          run(EditorController&, const OverlayItem*, const SlabHandleInput&);
    bool          hovered() const noexcept { return hover_.part != inspect::BoxPart::None; }
    inspect::BoxPart hovered_part() const noexcept { return hover_.part; }
    bool          active() const noexcept { return drag_.has_value(); }
    Obb           shown(const OverlayItem&) const;
    const Status& last_status() const& noexcept { return status_; }
    Status        last_status() const&& { return status_; }
    void          reset() noexcept { drag_.reset(); hover_ = {}; }

private:
    struct Drag {
        u64           key{};
        u64           generation{};
        u64           collision_revision{};
        inspect::BoxValue  start{};
        inspect::BoxHit    grab{};
        inspect::Ray       press{};
        Obb           staged;
    };
    inspect::BoxHit          hover_{};
    std::optional<Drag> drag_;
    Status              status_;
};

f32                 slab_handle_radius(const Obb&, const Vec3& eye, f32 metres_per_pixel);
// What the handles draw: the box's edges, its rings, and the dots (centre, then the six faces).
void                slab_handle_shapes(const Obb&, f32 radius, std::vector<OverlayLine>& lines, std::vector<Vec3>& dots);
std::array<Vec3, 8> obb_corners(const Obb&);

// Add Smoothing Collision: a Block All box (1 m) or panel (2 x 2 m, facing the camera) `distance` metres ahead of
// the eye, selected once placed.
Result<u64> place_smoothing_shape(EditorController&, codecs::SmoothingKind, const Vec3& eye, const Vec3& forward, f32 distance);

// The invisible blocks and walls the user placed, named and numbered as Scene lists them.
struct InvisibleShape {
    u64         key{};
    bool        wall{};
    Obb         box;
    std::string name;
};
std::vector<InvisibleShape> invisible_shapes(const EditorController&);

enum class OverlayFault : u8 {
    None, RebuildEveryRefresh, NoCommit, PlaceBehind, IgnoreMoves, BuildThrows, LaunchMidDrag,
    FreeInline,     // what a landed build replaces is freed in the adopting frame
    CopyOnLaunch,   // a launch copies the Document afresh instead of writing over the last copy
    StaleSnapshot,  // a snapshot refresh keeps a changed resource's old bytes
    StaleShared,    // the shared shipped-collision key leaves out the edit revision
    SlowJob,        // the build sleeps 500 ms before it starts
};
void         set_overlay_fault(OverlayFault) noexcept;
OverlayFault overlay_fault() noexcept;

}  // namespace echo::ui

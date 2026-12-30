#pragma once
// VISZONES 5.11 preview (VZ5c): what the game draws from a point or from a zone. Every answer is read from the PVS
// the export ships (plan_shipped_pvs with the export's game files), so the preview cannot drift from the export.
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <echo/assembler/stock_files.hpp>
#include <echo/assembler/visibility_policy.hpp>
#include <echo_contracts.hpp>
#include <ui/settled_work.hpp>

namespace echo::model { struct Document; }

namespace echo::ui {

class EditorController;
class MapCopy;

enum class VisPreviewDisplay : u8 { Off, Ghost, Hide };   // values match render::VisPreviewMask
struct VisPreviewSettings {
    VisPreviewDisplay               display{VisPreviewDisplay::Off};
    std::optional<model::VisZoneId> pinned;   // "as the game sees it" from this zone; nullopt: follow the camera
    bool operator==(const VisPreviewSettings&) const = default;
};
const VisPreviewSettings& vis_preview_settings();
void set_vis_preview_settings(const VisPreviewSettings&);
std::string_view vis_preview_display_name(VisPreviewDisplay) noexcept;
std::optional<VisPreviewDisplay> parse_vis_preview_display(std::string_view) noexcept;

inline constexpr u32 kVisPreviewNoActor = ~0u;
struct VisPreviewRow {
    u8  category{};
    u32 index{};
    u32 actor_slot{kVisPreviewNoActor};   // index into VisPreviewPlan::gated_actors
};
struct VisPreviewPlan {
    std::shared_ptr<const VisShipReport> shipped;   // shipped->pvs is the PVS the export writes
    std::vector<VisPreviewRow>           rows;      // vis_shipped_rows' order
    std::vector<ActorId>                 gated_actors;   // sorted: the actors owning at least one row
    std::vector<u64>                     first_cell;     // per PVS volume, then the cell count
    // Per cell: a player can be there. An edit surrounds the game's zones with ones that show the whole level; those
    // count only where the user built something, as for the Quest export (static_merge's leave_out_outer_cells).
    std::vector<bool>                    reachable;
    u64                                  generation{};
    const codecs::VisibilityResource* pvs() const noexcept { return shipped && shipped->pvs ? &*shipped->pvs : nullptr; }
};
VisPreviewPlan make_vis_preview_plan(const model::Document&, const StockFileFetch* files, u64 generation, const ScriptReach* scripts = nullptr);
// Makes the plan for the map as it is now. Takes seconds on a large level and reads only its own copies: call it on a worker.
// Empty while `copy` is still taking the map: ask again.
std::function<VisPreviewPlan()> vis_preview_job(const EditorController&, u64 generation, MapCopy& copy);

struct VisPreviewView {
    std::vector<u64>     cells;         // sorted
    std::vector<u32>     volumes;       // sorted, the volumes holding those cells
    std::vector<u8>      row_visible;   // per plan row
    std::vector<ActorId> culled;        // sorted: gated actors none of whose rows is drawn
    u32                  drawn_actors{}, gated_actors{};
    bool                 outside{};       // the PVS has volumes but none holds the point: the game draws nothing
    bool                 all_visible{};   // no volumes (or no PVS): everything is drawn from everywhere
};
std::vector<u64> vis_preview_cells_at(const VisPreviewPlan&, Vec3 p);
// Every cell of the zone, or that lies in it; nullopt when the shipped PVS has none.
std::optional<std::vector<u64>> vis_preview_cells_of_zone(const VisPreviewPlan&, model::VisZoneId);
VisPreviewView vis_preview_view(const VisPreviewPlan&, std::vector<u64> cells);
std::string vis_preview_zone_label(const VisPreviewPlan&, const VisPreviewView&);
std::string_view vis_ship_kind_name(VisShipKind) noexcept;

struct VisPreviewStamp {
    const void* doc{};
    std::size_t publishes{}, side_edits{};
    u64         graphs{};   // GraphStore::revision
    bool operator==(const VisPreviewStamp&) const = default;
};
VisPreviewStamp vis_preview_stamp(const EditorController&);

// One plan per edit stamp; a new stamp builds a new plan with the next generation.
class VisPreviewCache {
public:
    std::shared_ptr<const VisPreviewPlan> get(const model::Document&, VisPreviewStamp, const StockFileFetch* files, const ScriptReach* scripts = nullptr);
private:
    std::shared_ptr<const VisPreviewPlan> plan_;
    VisPreviewStamp                       stamp_{};
    u64                                   generation_{};
};
// The process cache, fresh for the controller's current edit, with the export's game files (the session corpus).
std::shared_ptr<const VisPreviewPlan> vis_preview_plan_of(const EditorController&);

// The viewport's side: once edits pause a worker makes the next plan, and the last one stays until it is ready. The
// view is recomputed only when the camera's cells, the pinned zone or the plan change, never per frame.
class VisPreviewService {
public:
    using Clock = std::chrono::steady_clock;
    // True when the culled set changed since the last call.
    bool update(const EditorController&, Vec3 eye, Clock::time_point now);
    bool reset();   // the preview went off or the level closed; true when a view was dropped
    const VisPreviewView*                 view() const noexcept { return view_ ? &*view_ : nullptr; }   // null until the first plan
    const std::shared_ptr<const VisPreviewPlan>& plan() const noexcept { return work_.last(); }
    bool updating() const noexcept { return updating_; }   // the plan is older than the last edit
    bool pinned_missing() const noexcept { return pinned_missing_; }
private:
    struct Stamp {
        VisPreviewStamp edit;
        u64             generation{}, graphs{};
        bool operator==(const Stamp&) const = default;
    };
    static Stamp stamp_of(const EditorController&);

    SettledWork<Stamp, VisPreviewPlan>    work_;
    Stamp                                 stamp_{};
    u64                                   plans_started_{};
    bool                                  updating_{}, pinned_missing_{};
    std::optional<VisPreviewView>         view_;
    u64                                   view_generation_{};
    std::optional<model::VisZoneId>       view_pinned_;
};
VisPreviewService& viewport_vis_preview();
// "From Stock zone 3: 412 of 655 objects drawn", or why nothing is culled.
std::string vis_preview_hud_text(const VisPreviewService&);

// Must-fail lever: the cache keeps serving the first plan after edits.
struct VisPreviewFaults {
    bool stale_plan{};
};
void set_vis_preview_faults(const VisPreviewFaults&);

}  // namespace echo::ui

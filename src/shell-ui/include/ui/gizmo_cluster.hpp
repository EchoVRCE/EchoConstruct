#pragma once
// UI_GIZMOS §5.5 and §3.3 (G2, frozen): screen-space clustering of gizmo icons and greedy label placement.
// Pure CPU, no ImGui.
#include <span>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::ui {

struct ClusterInput { f32 x, y; f32 depth; u16 priority; u32 item; u8 group; };   // group 0 = stock, 1 = owner-placed
// `anchor` and every entry of `members` are ClusterInput::item values. A cluster's members are contiguous in
// `members` from `first`, anchor first; clusters come in anchor rank order.
struct Cluster      { u32 anchor; u32 first; u32 count; };
struct ClusterResult { std::vector<Cluster> clusters; std::vector<u32> members; };

// Ranks inputs by (priority desc, depth asc, item asc), then each joins the nearest anchor of its own group
// within radius_px (3x3 cells of a radius-sized spatial hash) or becomes an anchor. O(n log n). Deterministic:
// the input order does not matter. radius_px <= 0 makes every input its own cluster.
namespace gizmo_cluster_detail {
struct CellSlot { u64 key; u32 head; u32 unused; };
}

class GizmoClusterer {
public:
    void run(std::span<const ClusterInput>, f32 radius_px, ClusterResult& out);

private:
    struct Ranked { u64 key; u32 item; u32 input; };
    struct Point  { f32 x, y; u32 group; };
    std::vector<Ranked>                          ranked_;
    std::vector<Point>                           points_;        // in rank order
    std::vector<u32>                             anchor_of_;     // per rank: index into anchor_rank_
    std::vector<u32>                             anchor_rank_;   // each anchor's rank
    std::vector<Point>                           anchor_points_;
    std::vector<u32>                             anchor_next_;   // per anchor: the next anchor in its cell's chain
    std::vector<gizmo_cluster_detail::CellSlot>  cells_;
    std::vector<u32>                             counts_;
};
// An item joins only an anchor of the same group, so an owner-placed item is never absorbed by a stock badge.

struct LabelBox { f32 x0, y0, x1, y1; u32 item; };
// Greedy in input order (the caller passes them in priority order): a box is placed when it overlaps no box
// placed before it. Empty or non-finite boxes, and boxes over 4096 cells of 64 px, are never placed. Touching
// edges do not overlap.
void place_labels(std::span<const LabelBox>, std::vector<u32>& placed_items);

}  // namespace echo::ui

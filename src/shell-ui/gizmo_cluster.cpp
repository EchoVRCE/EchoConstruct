// UI_GIZMOS §5.5: screen-space clustering and label placement.
#include <ui/gizmo_cluster.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <cstring>

namespace echo::ui {

namespace {

constexpr u32 kNone = 0xFFFFFFFFu;

i32 cell_of(f32 v, f32 inv_cell) noexcept {
    const f32 c = std::floor(v * inv_cell);
    if (!(c > -2.0e9f)) return std::numeric_limits<i32>::min() + 2;   // also NaN
    if (!(c < 2.0e9f)) return std::numeric_limits<i32>::max() - 2;
    return static_cast<i32>(c);
}

u64 cell_key(i32 cx, i32 cy) noexcept { return (static_cast<u64>(static_cast<u32>(cx)) << 32) | static_cast<u32>(cy); }

u64 mix(u64 k) noexcept {   // splitmix64 finaliser
    k ^= k >> 30;
    k *= 0xBF58476D1CE4E5B9ull;
    k ^= k >> 27;
    k *= 0x94D049BB133111EBull;
    return k ^ (k >> 31);
}

using gizmo_cluster_detail::CellSlot;

// Open addressing, linear probing: cell key -> head of a chain kept by the caller. Never deletes.
class CellTable {
public:
    explicit CellTable(std::vector<CellSlot>& slots) : slots_(slots) {}

    void reset(std::size_t expected) {
        std::size_t capacity = 16;
        while (capacity < expected * 2) capacity *= 2;
        slots_.assign(capacity, CellSlot{0, kNone, 0});
        mask_ = capacity - 1;
        size_ = 0;
    }
    u32 head(u64 key) const noexcept {
        for (std::size_t at = mix(key) & mask_;; at = (at + 1) & mask_) {
            const CellSlot& slot = slots_[at];
            if (slot.head == kNone) return kNone;
            if (slot.key == key) return slot.head;
        }
    }
    // Makes `value` the new head of `key`'s chain and returns the previous head (kNone for a new cell).
    u32 push(u64 key, u32 value) {
        if ((size_ + 1) * 2 > slots_.size()) grow();
        for (std::size_t at = mix(key) & mask_;; at = (at + 1) & mask_) {
            CellSlot& slot = slots_[at];
            if (slot.head == kNone) {
                slot = {key, value, 0};
                ++size_;
                return kNone;
            }
            if (slot.key == key) {
                const u32 previous = slot.head;
                slot.head = value;
                return previous;
            }
        }
    }

private:
    void grow() {
        std::vector<CellSlot> old = std::move(slots_);
        slots_.assign(old.size() * 2, CellSlot{0, kNone, 0});
        mask_ = slots_.size() - 1;
        for (const CellSlot& slot : old) {
            if (slot.head == kNone) continue;
            std::size_t at = mix(slot.key) & mask_;
            while (slots_[at].head != kNone) at = (at + 1) & mask_;
            slots_[at] = slot;
        }
    }

    std::vector<CellSlot>& slots_;
    std::size_t            mask_{};
    std::size_t            size_{};
};

// Ascending order of the key is ascending depth, for every float including negatives.
u32 ordered_bits(f32 depth) noexcept {
    u32 bits = 0;
    std::memcpy(&bits, &depth, sizeof bits);
    return (bits & 0x80000000u) ? ~bits : bits | 0x80000000u;
}

}  // namespace

void GizmoClusterer::run(std::span<const ClusterInput> in, f32 radius_px, ClusterResult& out) {
    out.clusters.clear();
    out.members.clear();
    const u32 n = static_cast<u32>(in.size());
    // Sorting packed values, not indices into `in`, keeps the O(n log n) step in cache.
    ranked_.resize(n);
    for (u32 i = 0; i < n; ++i) {
        const ClusterInput& c = in[i];
        ranked_[i] = {(static_cast<u64>(0xFFFFu - c.priority) << 48) | (static_cast<u64>(ordered_bits(c.depth)) << 16), c.item, i};
    }
    std::sort(ranked_.begin(), ranked_.end(), [](const Ranked& a, const Ranked& b) {
        if (a.key != b.key) return a.key < b.key;
        if (a.item != b.item) return a.item < b.item;
        return a.input < b.input;
    });
    points_.resize(n);
    for (u32 r = 0; r < n; ++r) {
        const ClusterInput& c = in[ranked_[r].input];
        points_[r] = {c.x, c.y, c.group};
    }

    anchor_of_.resize(n);
    anchor_rank_.clear();
    anchor_points_.clear();
    anchor_next_.clear();
    if (radius_px > 0.f) {
        CellTable cells(cells_);
        cells.reset(n);
        const f32 inv_cell = 1.f / radius_px;
        const f32 radius2 = radius_px * radius_px;
        for (u32 r = 0; r < n; ++r) {
            const Point p = points_[r];
            const i32 cx = cell_of(p.x, inv_cell);
            const i32 cy = cell_of(p.y, inv_cell);
            u32 best = kNone;
            f32 best_d2 = radius2;
            for (i32 dy = -1; dy <= 1; ++dy) {
                for (i32 dx = -1; dx <= 1; ++dx) {
                    for (u32 a = cells.head(cell_key(cx + dx, cy + dy)); a != kNone; a = anchor_next_[a]) {
                        const Point q = anchor_points_[a];
                        if (q.group != p.group) continue;
                        const f32 ex = q.x - p.x;
                        const f32 ey = q.y - p.y;
                        const f32 d2 = ex * ex + ey * ey;
                        if (d2 < best_d2 || (d2 == best_d2 && a < best)) {
                            best = a;
                            best_d2 = d2;
                        }
                    }
                }
            }
            if (best == kNone) {
                best = static_cast<u32>(anchor_rank_.size());
                anchor_rank_.push_back(r);
                anchor_points_.push_back(p);
                anchor_next_.push_back(cells.push(cell_key(cx, cy), best));
            }
            anchor_of_[r] = best;
        }
    } else {
        for (u32 r = 0; r < n; ++r) {
            anchor_of_[r] = r;
            anchor_rank_.push_back(r);
        }
    }

    const u32 anchor_count = static_cast<u32>(anchor_rank_.size());
    counts_.assign(anchor_count, 0);
    for (u32 r = 0; r < n; ++r) ++counts_[anchor_of_[r]];
    out.clusters.resize(anchor_count);
    u32 first = 0;
    for (u32 a = 0; a < anchor_count; ++a) {
        out.clusters[a] = {ranked_[anchor_rank_[a]].item, first, 0};
        first += counts_[a];
    }
    out.members.resize(n);
    // Rank order puts each anchor ahead of the members that joined it.
    for (u32 r = 0; r < n; ++r) {
        Cluster& c = out.clusters[anchor_of_[r]];
        out.members[c.first + c.count++] = ranked_[r].item;
    }
}

void place_labels(std::span<const LabelBox> boxes, std::vector<u32>& placed_items) {
    placed_items.clear();
    constexpr f32 kCell = 64.f;
    constexpr f32 kInvCell = 1.f / kCell;
    constexpr i64 kMaxCellsPerBox = 4096;
    std::vector<CellSlot> slots;
    CellTable cells(slots);
    cells.reset(boxes.size() * 2);
    std::vector<u32> placed;        // box index per chain node
    std::vector<u32> next;          // chain link per node
    for (u32 b = 0; b < boxes.size(); ++b) {
        const LabelBox& box = boxes[b];
        if (!(box.x0 < box.x1) || !(box.y0 < box.y1) || !std::isfinite(box.x1 - box.x0) || !std::isfinite(box.y1 - box.y0)) continue;
        const i32 cx0 = cell_of(box.x0, kInvCell), cx1 = cell_of(box.x1, kInvCell);
        const i32 cy0 = cell_of(box.y0, kInvCell), cy1 = cell_of(box.y1, kInvCell);
        if ((static_cast<i64>(cx1) - cx0 + 1) * (static_cast<i64>(cy1) - cy0 + 1) > kMaxCellsPerBox) continue;
        bool overlaps = false;
        for (i32 cy = cy0; cy <= cy1 && !overlaps; ++cy) {
            for (i32 cx = cx0; cx <= cx1 && !overlaps; ++cx) {
                for (u32 node = cells.head(cell_key(cx, cy)); node != kNone; node = next[node]) {
                    const LabelBox& other = boxes[placed[node]];
                    if (box.x0 < other.x1 && other.x0 < box.x1 && box.y0 < other.y1 && other.y0 < box.y1) {
                        overlaps = true;
                        break;
                    }
                }
            }
        }
        if (overlaps) continue;
        for (i32 cy = cy0; cy <= cy1; ++cy) {
            for (i32 cx = cx0; cx <= cx1; ++cx) {
                const u32 node = static_cast<u32>(placed.size());
                placed.push_back(b);
                next.push_back(cells.push(cell_key(cx, cy), node));
            }
        }
        placed_items.push_back(box.item);
    }
}

}  // namespace echo::ui

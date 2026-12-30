#include <echo/renderer/box_bvh.hpp>

namespace echo::render {
namespace {

constexpr f32 kInfinity = std::numeric_limits<f32>::infinity();
constexpr u32 kLeafSize = 4;
constexpr u32 kBins = 12;
// Past this depth a node splits at the centroid median, so the depth (and the walk's stack) is bounded.
constexpr u32 kSahDepth = 48;

inline f32  axis(Vec3 v, u32 a) noexcept { return a == 0 ? v.x : a == 1 ? v.y : v.z; }
inline Vec3 vmin(Vec3 a, Vec3 b) noexcept { return Vec3{std::min(a.x, b.x), std::min(a.y, b.y), std::min(a.z, b.z)}; }
inline Vec3 vmax(Vec3 a, Vec3 b) noexcept { return Vec3{std::max(a.x, b.x), std::max(a.y, b.y), std::max(a.z, b.z)}; }

f32 half_area(Vec3 lo, Vec3 hi) noexcept {
    const Vec3 e{hi.x - lo.x, hi.y - lo.y, hi.z - lo.z};
    return e.x < 0.f ? 0.f : e.x * e.y + e.y * e.z + e.z * e.x;
}

}  // namespace

void BoxBvh::build(std::span<const Vec3> lo, std::span<const Vec3> hi, std::span<const Vec3> centre) {
    const u32 items = static_cast<u32>(lo.size());
    nodes_.clear();
    order_.resize(items);
    if (items == 0) return;
    for (u32 i = 0; i < items; ++i) order_[i] = i;

    struct Task {
        u32 node, first, count, depth;
    };
    nodes_.reserve(2 * static_cast<std::size_t>(items) / kLeafSize + 2);
    nodes_.push_back({});
    std::vector<Task> tasks{{0, 0, items, 0}};
    while (!tasks.empty()) {
        const Task task = tasks.back();
        tasks.pop_back();
        Vec3 box_lo{kInfinity, kInfinity, kInfinity};
        Vec3 box_hi{-kInfinity, -kInfinity, -kInfinity};
        Vec3 c_lo = box_lo;
        Vec3 c_hi = box_hi;
        for (u32 i = task.first; i < task.first + task.count; ++i) {
            const u32 t = order_[i];
            box_lo = vmin(box_lo, lo[t]);
            box_hi = vmax(box_hi, hi[t]);
            c_lo = vmin(c_lo, centre[t]);
            c_hi = vmax(c_hi, centre[t]);
        }
        Node& node = nodes_[task.node];
        node.lo = box_lo;
        node.hi = box_hi;
        node.first = task.first;
        node.count = task.count;
        if (task.count <= kLeafSize) continue;

        u32 split_axis = 0;
        f32 widest = -1.f;
        for (u32 a = 0; a < 3; ++a) {
            if (axis(c_hi, a) - axis(c_lo, a) > widest) {
                widest = axis(c_hi, a) - axis(c_lo, a);
                split_axis = a;
            }
        }
        if (!(widest > 0.f)) {
            if (task.count <= 64) continue;   // coincident centroids: no split separates them
        }

        u32  mid = 0;
        bool use_median = task.depth >= kSahDepth || !(widest > 0.f);
        if (!use_median) {
            f32 best_cost = static_cast<f32>(task.count) * half_area(box_lo, box_hi);   // the leaf's cost
            u32 best_axis = 3;
            u32 best_bin = 0;
            for (u32 a = 0; a < 3; ++a) {
                const f32 a_lo = axis(c_lo, a);
                const f32 extent = axis(c_hi, a) - a_lo;
                if (!(extent > 0.f)) continue;
                const f32 scale = static_cast<f32>(kBins) / extent;
                u32       bin_count[kBins] = {};
                Vec3      bin_lo[kBins];
                Vec3      bin_hi[kBins];
                for (u32 b = 0; b < kBins; ++b) {
                    bin_lo[b] = Vec3{kInfinity, kInfinity, kInfinity};
                    bin_hi[b] = Vec3{-kInfinity, -kInfinity, -kInfinity};
                }
                for (u32 i = task.first; i < task.first + task.count; ++i) {
                    const u32 t = order_[i];
                    const u32 b = std::min(kBins - 1, static_cast<u32>((axis(centre[t], a) - a_lo) * scale));
                    ++bin_count[b];
                    bin_lo[b] = vmin(bin_lo[b], lo[t]);
                    bin_hi[b] = vmax(bin_hi[b], hi[t]);
                }
                f32  right_area[kBins] = {};
                u32  right_count[kBins] = {};
                Vec3 r_lo{kInfinity, kInfinity, kInfinity};
                Vec3 r_hi{-kInfinity, -kInfinity, -kInfinity};
                u32  r_count = 0;
                for (u32 b = kBins - 1; b > 0; --b) {
                    r_lo = vmin(r_lo, bin_lo[b]);
                    r_hi = vmax(r_hi, bin_hi[b]);
                    r_count += bin_count[b];
                    right_area[b] = half_area(r_lo, r_hi);
                    right_count[b] = r_count;
                }
                Vec3 l_lo{kInfinity, kInfinity, kInfinity};
                Vec3 l_hi{-kInfinity, -kInfinity, -kInfinity};
                u32  l_count = 0;
                for (u32 b = 0; b + 1 < kBins; ++b) {
                    l_lo = vmin(l_lo, bin_lo[b]);
                    l_hi = vmax(l_hi, bin_hi[b]);
                    l_count += bin_count[b];
                    if (l_count == 0 || right_count[b + 1] == 0) continue;
                    const f32 cost = static_cast<f32>(l_count) * half_area(l_lo, l_hi)
                                     + static_cast<f32>(right_count[b + 1]) * right_area[b + 1];
                    if (cost < best_cost) {
                        best_cost = cost;
                        best_axis = a;
                        best_bin = b;
                    }
                }
            }
            if (best_axis == 3) {
                if (task.count <= 16) continue;   // no split beats a leaf this small
                use_median = true;
            } else {
                const f32  a_lo = axis(c_lo, best_axis);
                const f32  scale = static_cast<f32>(kBins) / (axis(c_hi, best_axis) - a_lo);
                const auto begin = order_.begin() + task.first;
                const auto split = std::partition(begin, begin + task.count, [&](u32 t) {
                    return std::min(kBins - 1, static_cast<u32>((axis(centre[t], best_axis) - a_lo) * scale)) <= best_bin;
                });
                mid = static_cast<u32>(split - order_.begin());
                if (mid == task.first || mid == task.first + task.count) use_median = true;
            }
        }
        if (use_median) {
            const auto begin = order_.begin() + task.first;
            mid = task.first + task.count / 2;
            std::nth_element(begin, order_.begin() + mid, begin + task.count, [&](u32 x, u32 y) {
                return axis(centre[x], split_axis) < axis(centre[y], split_axis);
            });
        }
        const u32 left = static_cast<u32>(nodes_.size());
        nodes_.push_back({});
        nodes_.push_back({});
        nodes_[task.node].first = left;
        nodes_[task.node].count = 0;
        tasks.push_back({left, task.first, mid - task.first, task.depth + 1});
        tasks.push_back({left + 1, mid, task.first + task.count - mid, task.depth + 1});
    }
}

void BoxBvh::refit(std::span<const Vec3> lo, std::span<const Vec3> hi) {
    // build() appends children after their parent, so a reverse sweep sees both children first.
    for (std::size_t n = nodes_.size(); n-- > 0;) {
        Node& node = nodes_[n];
        if (node.count > 0) {
            node.lo = lo[order_[node.first]];
            node.hi = hi[order_[node.first]];
            for (u32 i = node.first + 1; i < node.first + node.count; ++i) {
                node.lo = vmin(node.lo, lo[order_[i]]);
                node.hi = vmax(node.hi, hi[order_[i]]);
            }
        } else {
            node.lo = vmin(nodes_[node.first].lo, nodes_[node.first + 1].lo);
            node.hi = vmax(nodes_[node.first].hi, nodes_[node.first + 1].hi);
        }
    }
}

}  // namespace echo::render

#pragma once
// A bounding-volume hierarchy over item boxes (binned SAH), walked front to back along a ray. ModelFaces
// builds one over a model's triangles; LiveScene's pick builds one per mesh group and one over placements.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <span>
#include <utility>
#include <vector>

#include <echo/renderer/affine.hpp>

namespace echo::render {

// pick_bvh_tests' must-fail: every leaf the walk reaches skips its last item.
inline bool g_mutant_bvh_drop_leaf_item = false;

namespace bvh_detail {

struct RayBoxes {
    f32  o[3];
    f32  inv[3];
    bool parallel[3];
};

inline RayBoxes ray_boxes(Vec3 o, Vec3 d) noexcept {
    RayBoxes  r{};
    const f32 dd[3] = {d.x, d.y, d.z};
    r.o[0] = o.x;
    r.o[1] = o.y;
    r.o[2] = o.z;
    for (int a = 0; a < 3; ++a) {
        r.parallel[a] = std::fabs(dd[a]) < 1e-20f;
        r.inv[a] = r.parallel[a] ? 0.f : 1.f / dd[a];
    }
    return r;
}

// Slab test clipped to t >= 0. The exit is widened by a few ulps so rounding in the slabs never
// rejects a box whose item the exact test hits (item boxes are padded for the same reason).
inline bool enter_box(const RayBoxes& r, Vec3 lo, Vec3 hi, f32& t_enter) noexcept {
    const f32 l[3] = {lo.x, lo.y, lo.z};
    const f32 h[3] = {hi.x, hi.y, hi.z};
    f32       enter = 0.f;
    f32       exit = std::numeric_limits<f32>::infinity();
    for (int a = 0; a < 3; ++a) {
        if (r.parallel[a]) {
            if (r.o[a] < l[a] || r.o[a] > h[a]) return false;
            continue;
        }
        f32 t0 = (l[a] - r.o[a]) * r.inv[a];
        f32 t1 = (h[a] - r.o[a]) * r.inv[a];
        if (t0 > t1) std::swap(t0, t1);
        enter = (std::max)(enter, t0);
        exit = (std::min)(exit, t1 * 1.0000005f);
    }
    if (enter > exit) return false;
    t_enter = enter;
    return true;
}

}  // namespace bvh_detail

// A triangle's box, padded so slab rounding never rejects a triangle ray_triangle hits, and its centre.
inline void triangle_box(Vec3 a, Vec3 b, Vec3 c, Vec3& lo, Vec3& hi, Vec3& centre) noexcept {
    const Vec3 l{(std::min)({a.x, b.x, c.x}), (std::min)({a.y, b.y, c.y}), (std::min)({a.z, b.z, c.z})};
    const Vec3 h{(std::max)({a.x, b.x, c.x}), (std::max)({a.y, b.y, c.y}), (std::max)({a.z, b.z, c.z})};
    const f32  reach = (std::max)({std::fabs(l.x), std::fabs(l.y), std::fabs(l.z), std::fabs(h.x), std::fabs(h.y), std::fabs(h.z)});
    const f32  pad = 1e-6f * (1.f + reach);
    lo = Vec3{l.x - pad, l.y - pad, l.z - pad};
    hi = Vec3{h.x + pad, h.y + pad, h.z + pad};
    centre = Vec3{(l.x + h.x) * 0.5f, (l.y + h.y) * 0.5f, (l.z + h.z) * 0.5f};
}

class BoxBvh {
public:
    struct Node {
        Vec3 lo;
        u32  first;   // leaf: first entry of the item order; inner: the left child (the right is first + 1)
        Vec3 hi;
        u32  count;   // 0 for an inner node
    };

    // Item i spans [lo[i], hi[i]] (padding included) and is split by centre[i].
    void build(std::span<const Vec3> lo, std::span<const Vec3> hi, std::span<const Vec3> centre);
    // The same items with new boxes: every node's bounds follow them, the topology stays.
    void refit(std::span<const Vec3> lo, std::span<const Vec3> hi);

    std::size_t node_count() const noexcept { return nodes_.size(); }
    std::size_t memory_bytes() const noexcept { return nodes_.capacity() * sizeof(Node) + order_.capacity() * sizeof(u32); }

    // Calls visit(item) for each item of every leaf the ray (t >= 0) reaches, nearer subtrees first,
    // skipping subtrees entered beyond `prune_beyond`, which visit may lower. Returns the nodes visited.
    template <class Visit>
    u32 walk(Vec3 origin, Vec3 dir, const f32& prune_beyond, Visit&& visit) const;
    // Calls visit(item) for each item of every leaf whose box overlaps [lo, hi]. Returns the nodes visited.
    template <class Visit>
    u32 walk_box(Vec3 lo, Vec3 hi, Visit&& visit) const;

private:
    static constexpr u32 kStackSize = 128;   // build() bounds the depth well below this

    std::vector<Node> nodes_;
    std::vector<u32>  order_;
};

template <class Visit>
u32 BoxBvh::walk(Vec3 origin, Vec3 dir, const f32& prune_beyond, Visit&& visit) const {
    if (nodes_.empty()) return 0;
    const bvh_detail::RayBoxes rays = bvh_detail::ray_boxes(origin, dir);
    struct Entry {
        u32 node;
        f32 enter;
    };
    Entry stack[kStackSize];
    u32   depth = 0;
    u32   visited = 0;
    f32   root_enter = 0.f;
    if (!bvh_detail::enter_box(rays, nodes_[0].lo, nodes_[0].hi, root_enter)) return 1;
    stack[depth++] = {0, root_enter};
    while (depth > 0) {
        const Entry entry = stack[--depth];
        if (entry.enter > prune_beyond) continue;
        ++visited;
        const Node& node = nodes_[entry.node];
        if (node.count > 0) {
            const u32 end = node.first + node.count - (g_mutant_bvh_drop_leaf_item ? 1 : 0);
            for (u32 i = node.first; i < end; ++i) visit(order_[i]);
            continue;
        }
        f32        enter_left = 0.f;
        f32        enter_right = 0.f;
        const bool left = bvh_detail::enter_box(rays, nodes_[node.first].lo, nodes_[node.first].hi, enter_left);
        const bool right = bvh_detail::enter_box(rays, nodes_[node.first + 1].lo, nodes_[node.first + 1].hi, enter_right);
        // The nearer child is pushed last, so it is visited first.
        if (left && right) {
            const bool left_first = enter_left <= enter_right;
            stack[depth++] = left_first ? Entry{node.first + 1, enter_right} : Entry{node.first, enter_left};
            stack[depth++] = left_first ? Entry{node.first, enter_left} : Entry{node.first + 1, enter_right};
        } else if (left) {
            stack[depth++] = {node.first, enter_left};
        } else if (right) {
            stack[depth++] = {node.first + 1, enter_right};
        }
    }
    return visited;
}

template <class Visit>
u32 BoxBvh::walk_box(Vec3 lo, Vec3 hi, Visit&& visit) const {
    if (nodes_.empty()) return 0;
    u32 stack[kStackSize];
    u32 depth = 0;
    u32 visited = 0;
    stack[depth++] = 0;
    while (depth > 0) {
        const Node& node = nodes_[stack[--depth]];
        ++visited;
        if (node.lo.x > hi.x || node.hi.x < lo.x || node.lo.y > hi.y || node.hi.y < lo.y || node.lo.z > hi.z || node.hi.z < lo.z) continue;
        if (node.count > 0) {
            const u32 end = node.first + node.count - (g_mutant_bvh_drop_leaf_item ? 1 : 0);
            for (u32 i = node.first; i < end; ++i) visit(order_[i]);
            continue;
        }
        stack[depth++] = node.first;
        stack[depth++] = node.first + 1;
    }
    return visited;
}

}  // namespace echo::render

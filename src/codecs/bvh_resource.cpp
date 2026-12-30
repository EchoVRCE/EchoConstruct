#include <echo/codecs/bvh_resource.hpp>
#include <echo/foundation/work_counters.hpp>

#include <algorithm>
#include <atomic>
#include <array>
#include <cmath>
#include <cstring>
#include <future>
#include <limits>
#include <memory>
#include <numeric>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

namespace echo::codecs {
namespace {

constexpr std::size_t kRowsPerTriangle = 14;

// Stock's packing, measured on every non-empty level by bvh_parity_tests: Embree 1.0's object-binning
// SAH over Triangle4 blocks. A range becomes a leaf once intersecting it whole costs no more than one
// traversal step plus its best split, and a leaf never holds more than kMaxLeafTriangles.
constexpr std::size_t kMaxLeafTriangles = 31;
constexpr std::size_t kMaxBins = 32;
constexpr f32 kTraversalCost = 1.f;
constexpr f32 kIntersectionCost = 1.f;
constexpr u32 kMaxFirstQuad = (1u << 26) - 1;   // 31 - 5 bits of the leaf payload
constexpr std::size_t kMaxNodes = std::size_t{1} << 28;   // node index * 8 must stay below bit 31

constexpr f32 kInf = std::numeric_limits<f32>::infinity();

Diagnostic blocking(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = "CBVHResourceWin10";
    return d;
}

template <class T>
Result<T> refuse(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{blocking(std::move(code), std::move(message))});
}

Status refuse_status(std::string code, std::string message) {
    return Status(std::vector<Diagnostic>{blocking(std::move(code), std::move(message))});
}

u32 rd_u32(std::span<const u8> b, std::size_t o) noexcept {
    u32 v = 0;
    std::memcpy(&v, b.data() + o, 4);
    return v;
}

f32 rd_f32(std::span<const u8> b, std::size_t o) noexcept {
    f32 v = 0;
    std::memcpy(&v, b.data() + o, 4);
    return v;
}

u64 rd_u64(std::span<const u8> b, std::size_t o) noexcept {
    u64 v = 0;
    std::memcpy(&v, b.data() + o, 8);
    return v;
}

void wr(std::vector<u8>& b, std::size_t o, const void* v, std::size_t n) { std::memcpy(b.data() + o, v, n); }

Vec3 sub(Vec3 a, Vec3 b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 cross(Vec3 a, Vec3 b) noexcept {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
f32 dot(Vec3 a, Vec3 b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
f32 axis_of(Vec3 v, int axis) noexcept { return axis == 0 ? v.x : axis == 1 ? v.y : v.z; }

// The stock header with the two block sizes filled in; every other byte is fixed on 32/32 levels.
std::vector<u8> header_for(u64 a_bytes, u64 b_bytes) {
    std::vector<u8> h(kBvhHeaderBytes, 0);
    const u32 one = 1;
    wr(h, 8, &a_bytes, 8);
    wr(h, 28, &one, 4);
    wr(h, 40, &b_bytes, 8);
    wr(h, 60, &one, 4);
    return h;
}

struct Box {
    Vec3 lo{kInf, kInf, kInf};
    Vec3 hi{-kInf, -kInf, -kInf};

    void grow(Vec3 p) noexcept {
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    void grow(const Box& b) noexcept {
        if (b.lo.x > b.hi.x) return;   // an empty bin's inverted bounds would otherwise flood this box
        grow(b.lo);
        grow(b.hi);
    }
    f32 half_area() const noexcept {
        if (lo.x > hi.x) return 0.f;
        const Vec3 d = sub(hi, lo);
        return d.x * d.y + d.y * d.z + d.z * d.x;
    }
};

// Stock boxes are float-tight, and a traverser's slab test rounds: on 1 of 2.6 million test rays a
// tight rebuilt box rejected a ray that grazed its face and the nearest hit was lost. Growing each
// face by 0.1 mm plus 1 ppm of its coordinate only ever adds box hits, never removes one.
Box padded(Box b) noexcept {
    auto out = [](f32 v, f32 dir) { return v + dir * (1e-4f + 1e-6f * std::fabs(v)); };
    b.lo = {out(b.lo.x, -1.f), out(b.lo.y, -1.f), out(b.lo.z, -1.f)};
    b.hi = {out(b.hi.x, 1.f), out(b.hi.y, 1.f), out(b.hi.z, 1.f)};
    return b;
}

struct Prim {
    Box box;
    Vec3 center;   // lo + hi: twice the centroid, the coordinate Embree bins on
    u32 slot;
};

std::size_t blocks(std::size_t triangles) noexcept { return (triangles + 3) / 4; }

struct Range {
    std::size_t begin, end;
    Box box;       // the triangles' bounds
    Box centers;   // the bounds of their centers
    std::size_t size() const noexcept { return end - begin; }
};

// The best binned object split of a range; axis < 0 when every center falls in one bin.
struct Split {
    f32 cost = kInf;   // sum over both sides of half-area * Triangle4 blocks
    int axis = -1;
    std::size_t bin = 0;
    f32 offset = 0.f;
    f32 scale = 0.f;
    std::size_t bins = 0;
};

// One child lane of a node: either split here (`halves`, each built on its own thread), or a part made in one pass,
// numbered from 0, whose node 0 stands in for the parent. Part is what the pass made: a tree, or only its counts.
template <class Part>
struct Lane {
    Box                                  box;
    std::unique_ptr<std::array<Lane, 2>> halves;
    Part                                 part;
};

struct Bins {
    Box         box[3][kMaxBins];
    std::size_t count[3][kMaxBins]{};
};

// Measuring and binning only take minima, maxima and counts, so a big range is scanned in slices on several threads
// and the slices merged in any order give the one-pass values.
constexpr std::size_t kSlicedFrom = std::size_t{1} << 17;

std::atomic<std::size_t> g_forced_slices{0};

std::size_t slice_count(std::size_t n) {
    if (n < kSlicedFrom) return 1;
    const std::size_t forced = g_forced_slices.load(std::memory_order_relaxed);
    return forced != 0 ? forced : std::clamp<std::size_t>(std::thread::hardware_concurrency(), 1, 8);
}

// Calls scan(slice, begin, end) on `slices` near-equal parts of [begin, end), the first on this thread. A scan only
// reads prims and writes its own slot, so it cannot throw.
template <class Scan>
void in_slices(std::size_t begin, std::size_t end, std::size_t slices, const Scan& scan) {
    const auto at = [&](std::size_t s) { return begin + (end - begin) * s / slices; };
    std::vector<std::jthread> rest;
    rest.reserve(slices);
    for (std::size_t s = 1; s < slices; ++s) rest.emplace_back([&scan, s, b = at(s), e = at(s + 1)] { scan(s, b, e); });
    scan(0, begin, at(1));
}

// A half waits on its own halves, and nested waits on a pool (MSVC's std::async) progress only as fast as the pool adds
// threads, so each half gets a thread of its own. The task's exception reaches get().
template <class Fn>
class OwnThread {
public:
    using Value = std::invoke_result_t<Fn&>;
    explicit OwnThread(Fn fn) : task_(std::move(fn)), result_(task_.get_future()), thread_(std::move(task_)) {}
    Value get() { return result_.get(); }

private:
    std::packaged_task<Value()> task_;
    std::future<Value>          result_;
    std::jthread                thread_;
};

// The splits build_bvh and bvh_depth share: the same prims, the same find_split, apply and is_leaf, in the same
// parallel parts. A split reads only its own range of prims, never the tree being written, so the depth counted
// is the depth of the tree built.
class Splitter {
protected:
    explicit Splitter(std::span<const BvhTriangle> slots) {
        prims_.resize(slots.size());
        in_slices(0, slots.size(), slice_count(slots.size()), [&](std::size_t, std::size_t begin, std::size_t end) {
            for (std::size_t i = begin; i < end; ++i) {
                // Bound the triangle as the traverser reconstructs it, not as the caller gave it:
                // v0 - (v0 - v1) can land an ulp away from v1.
                Box b;
                b.grow(slots[i].v0);
                b.grow(slots[i].v1());
                b.grow(slots[i].v2());
                prims_[i] = {b, {b.lo.x + b.hi.x, b.lo.y + b.hi.y, b.lo.z + b.hi.z}, static_cast<u32>(i)};
            }
        });
    }

    static Status refuse_nodes() { return refuse_status("BVH.BUILD.NODES", "the tree needs more than 2^28 nodes"); }
    static Status refuse_quads() {
        return refuse_status("BVH.BUILD.QUADS", "the triangle block outgrows the leaf ref's 26-bit quad index");
    }

    // A big level's tree is built in parts on several threads, then written out in the one-pass order. The splits
    // read only their own range, and the ranges of different parts never overlap, so every split, every partition
    // and so every byte is what the single pass gives.
    // SAH splits can be lopsided (one 823,424-prim set splits 709,265 / 114,159), so lanes split by size, not depth.
    static constexpr std::size_t kParallelFrom = std::size_t{1} << 15;

    template <class Part, class OnePass>
    std::array<Lane<Part>, 2> lanes_of(std::size_t begin, std::size_t mid, std::size_t end, const OnePass& one_pass) {
        if (end - begin < kParallelFrom) return {lane_of<Part>(begin, mid, one_pass), lane_of<Part>(mid, end, one_pass)};
        OwnThread left([&] { return lane_of<Part>(begin, mid, one_pass); });
        Lane<Part> right = lane_of<Part>(mid, end, one_pass);
        return {left.get(), std::move(right)};
    }

    // A range of at least kParallelFrom prims is never a leaf (kMaxLeafTriangles), so it splits as one pass would.
    template <class Part, class OnePass>
    Lane<Part> lane_of(std::size_t begin, std::size_t end, const OnePass& one_pass) {
        Lane<Part> lane;
        if (end - begin >= kParallelFrom) {
            const Range r = measure(begin, end);
            lane.box = padded(r.box);
            const std::size_t mid = apply(r, find_split(r));
            lane.halves = std::make_unique<std::array<Lane<Part>, 2>>(lanes_of<Part>(begin, mid, end, one_pass));
            return lane;
        }
        lane.part = one_pass(begin, end);
        return lane;
    }

    Range measure(std::size_t begin, std::size_t end) const {
        const std::size_t slices = slice_count(end - begin);
        if (slices == 1) return measure_slice(begin, end);
        std::vector<Range> parts(slices);
        in_slices(begin, end, slices, [&](std::size_t s, std::size_t b, std::size_t e) { parts[s] = measure_slice(b, e); });
        Range r{begin, end, {}, {}};
        for (const Range& part : parts) {
            r.box.grow(part.box);
            r.centers.grow(part.centers);
        }
        return r;
    }

    Range measure_slice(std::size_t begin, std::size_t end) const {
        Range r{begin, end, {}, {}};
        for (std::size_t i = begin; i < end; ++i) {
            r.box.grow(prims_[i].box);
            r.centers.grow(prims_[i].center);
        }
        return r;
    }

    void bin_slice(std::size_t begin, std::size_t end, const f32 (&offset)[3], const f32 (&scale)[3], std::size_t bins,
                   Bins& out) const {
        for (std::size_t i = begin; i < end; ++i) {
            const Prim& p = prims_[i];
            for (int axis = 0; axis < 3; ++axis) {
                const std::size_t b = bin_of(axis_of(p.center, axis), offset[axis], scale[axis], bins);
                out.box[axis][b].grow(p.box);
                ++out.count[axis][b];
            }
        }
    }

    void bin(const Range& r, const f32 (&offset)[3], const f32 (&scale)[3], std::size_t bins, Bins& out) const {
        const std::size_t slices = slice_count(r.size());
        if (slices == 1) return bin_slice(r.begin, r.end, offset, scale, bins, out);
        std::vector<Bins> parts(slices);
        in_slices(r.begin, r.end, slices,
                  [&](std::size_t s, std::size_t b, std::size_t e) { bin_slice(b, e, offset, scale, bins, parts[s]); });
        for (const Bins& part : parts) {
            for (int axis = 0; axis < 3; ++axis) {
                for (std::size_t b = 0; b < bins; ++b) {
                    out.box[axis][b].grow(part.box[axis][b]);
                    out.count[axis][b] += part.count[axis][b];
                }
            }
        }
    }

    // Embree's leaf test: stop when the range fits a leaf and intersecting it whole is no dearer
    // than one traversal step plus the best split's cost.
    static bool is_leaf(const Range& r, const Split& s) {
        if (r.size() > kMaxLeafTriangles) return false;
        if (s.axis < 0) return true;
        const f32 area = r.box.half_area();
        return kIntersectionCost * area * static_cast<f32>(blocks(r.size()))
            <= kTraversalCost * area + kIntersectionCost * s.cost;
    }

    Split find_split(const Range& r) const {
        const std::size_t n = r.size();
        const std::size_t bins = std::min(kMaxBins, static_cast<std::size_t>(4.f + 0.05f * static_cast<f32>(n)));
        f32 offset[3], scale[3];
        for (int axis = 0; axis < 3; ++axis) {
            offset[axis] = axis_of(r.centers.lo, axis);
            const f32 extent = axis_of(r.centers.hi, axis) - offset[axis];
            scale[axis] = extent > 0.f ? 0.99f * static_cast<f32>(bins) / extent : 0.f;
        }
        Bins binned;
        bin(r, offset, scale, bins, binned);
        const auto& bin_box = binned.box;
        const auto& bin_count = binned.count;
        Split best;
        for (int axis = 0; axis < 3; ++axis) {
            if (scale[axis] == 0.f) continue;
            f32 right_cost[kMaxBins]{};
            Box right;
            std::size_t right_n = 0;
            for (std::size_t b = bins - 1; b > 0; --b) {
                right.grow(bin_box[axis][b]);
                right_n += bin_count[axis][b];
                right_cost[b] = right.half_area() * static_cast<f32>(blocks(right_n));
            }
            Box left;
            std::size_t left_n = 0;
            for (std::size_t b = 1; b < bins; ++b) {
                left.grow(bin_box[axis][b - 1]);
                left_n += bin_count[axis][b - 1];
                if (left_n == 0 || left_n == n) continue;
                const f32 cost = left.half_area() * static_cast<f32>(blocks(left_n)) + right_cost[b];
                if (cost < best.cost) best = {cost, axis, b, offset[axis], scale[axis], bins};
            }
        }
        return best;
    }

    // Partitions the range around the split and returns the first index of the right side. With no
    // usable split (every center in one bin) the range is halved in place, as Embree does.
    std::size_t apply(const Range& r, const Split& s) {
        if (s.axis < 0) return r.begin + r.size() / 2;
        const auto it = std::partition(prims_.begin() + static_cast<std::ptrdiff_t>(r.begin),
                                       prims_.begin() + static_cast<std::ptrdiff_t>(r.end), [&](const Prim& p) {
                                           return bin_of(axis_of(p.center, s.axis), s.offset, s.scale, s.bins) < s.bin;
                                       });
        return static_cast<std::size_t>(it - prims_.begin());
    }

    static std::size_t bin_of(f32 c, f32 offset, f32 scale, std::size_t bins) noexcept {
        const f32 f = (c - offset) * scale;
        return f <= 0.f ? 0 : std::min(bins - 1, static_cast<std::size_t>(f));
    }

    std::vector<Prim> prims_;
};

class Builder : Splitter {
public:
    Builder(std::span<const BvhTriangle> slots, BvhResource& out) : Splitter(slots), slots_(slots), out_(out) {}

    Status run() {
        out_.nodes.push_back(BvhNode{});
        const Range root = measure(0, prims_.size());
        const Split root_split = find_split(root);
        if (is_leaf(root, root_split)) {
            // The root must be an internal node; its second child is an empty leaf under the first
            // child's box, so a ray that enters it tests nothing.
            const Box box = padded(root.box);
            BvhNode& node = out_.nodes[0];
            node.lo[0] = node.lo[1] = box.lo;
            node.hi[0] = node.hi[1] = box.hi;
            node.child[1] = kBvhEmptyRef;
            return place(root, 0, 0, out_);
        }
        const std::size_t mid = apply(root, root_split);
        const auto one_pass = [this](std::size_t begin, std::size_t end) {
            BuiltPart part;
            part.tree.nodes.push_back(BvhNode{});   // stands in for the lane's parent: its lane 0 gets the box and ref
            part.status = grow({{begin, end, 0, 0}}, part.tree);
            return part;
        };
        const std::array<Lane<BuiltPart>, 2> lanes = lanes_of<BuiltPart>(root.begin, mid, root.end, one_pass);
        if (Status left = emit(lanes[0], 0, 0); !left.ok()) return left;
        return emit(lanes[1], 0, 1);
    }

private:
    struct BuiltPart {
        BvhResource tree;
        Status      status;
    };

    struct Task {
        std::size_t begin, end, node;
        int lane;
    };

    // Depth first, left side first: the order the tree's nodes and triangles are numbered in.
    Status grow(std::vector<Task> tasks, BvhResource& out) {
        while (!tasks.empty()) {
            const Task t = tasks.back();
            tasks.pop_back();
            const Range r = measure(t.begin, t.end);
            const Box box = padded(r.box);
            out.nodes[t.node].lo[t.lane] = box.lo;
            out.nodes[t.node].hi[t.lane] = box.hi;
            const Split s = find_split(r);
            if (is_leaf(r, s)) {
                if (Status placed = place(r, t.node, t.lane, out); !placed.ok()) return placed;
                continue;
            }
            const std::size_t index = out.nodes.size();
            if (index >= kMaxNodes) return refuse_nodes();
            out.nodes.push_back(BvhNode{});
            out.nodes[t.node].child[t.lane] = static_cast<u32>(index * 8);
            const std::size_t m = apply(r, s);
            tasks.push_back({m, t.end, index, 1});
            tasks.push_back({t.begin, m, index, 0});
        }
        return {};
    }

    Status emit(const Lane<BuiltPart>& lane, std::size_t node, int side) {
        if (lane.halves == nullptr) return stitch(lane, node, side);
        out_.nodes[node].lo[side] = lane.box.lo;
        out_.nodes[node].hi[side] = lane.box.hi;
        const std::size_t index = out_.nodes.size();
        if (index >= kMaxNodes) return refuse_nodes();
        out_.nodes.push_back(BvhNode{});
        out_.nodes[node].child[side] = static_cast<u32>(index * 8);
        if (Status left = emit((*lane.halves)[0], index, 0); !left.ok()) return left;
        return emit((*lane.halves)[1], index, 1);
    }

    // A part's node i (from 1) lands at node_base + i, its quad q at quad_base + q.
    Status stitch(const Lane<BuiltPart>& lane, std::size_t node, int side) {
        if (!lane.part.status.ok()) return lane.part.status;
        const std::size_t node_base = out_.nodes.size() - 1;
        const std::size_t quad_base = out_.triangles.size() / 4;
        if (lane.part.tree.nodes.size() > 1 && node_base + lane.part.tree.nodes.size() - 1 >= kMaxNodes) return refuse_nodes();
        bool too_far = false;
        const auto relocate = [&](u32 ref) {
            if (ref == kBvhEmptyRef) return ref;
            if ((ref & kBvhLeafBit) == 0u) return static_cast<u32>((ref / 8 + node_base) * 8);
            const std::size_t first_quad = ((ref >> 5) & kMaxFirstQuad) + quad_base;
            too_far = too_far || first_quad > kMaxFirstQuad;
            return kBvhLeafBit | static_cast<u32>(first_quad << 5) | (ref & 31u);
        };
        const BvhNode& head = lane.part.tree.nodes[0];
        out_.nodes[node].lo[side] = head.lo[0];
        out_.nodes[node].hi[side] = head.hi[0];
        out_.nodes[node].child[side] = relocate(head.child[0]);
        for (std::size_t i = 1; i < lane.part.tree.nodes.size(); ++i) {
            BvhNode& n = out_.nodes.emplace_back(lane.part.tree.nodes[i]);
            n.child[0] = relocate(n.child[0]);
            n.child[1] = relocate(n.child[1]);
        }
        if (too_far) return refuse_quads();
        out_.triangles.insert(out_.triangles.end(), lane.part.tree.triangles.begin(), lane.part.tree.triangles.end());
        return {};
    }

    Status place(const Range& r, std::size_t node, int lane, BvhResource& out) const {
        const std::size_t first_quad = out.triangles.size() / 4;
        if (first_quad > kMaxFirstQuad) return refuse_quads();
        for (std::size_t i = r.begin; i < r.end; ++i) out.triangles.push_back(slots_[prims_[i].slot]);
        while (out.triangles.size() % 4 != 0) out.triangles.push_back(BvhTriangle{});
        const std::size_t quads = out.triangles.size() / 4 - first_quad;
        out.nodes[node].child[lane] = kBvhLeafBit | static_cast<u32>(first_quad << 5) | static_cast<u32>(quads);
        return {};
    }

    std::span<const BvhTriangle> slots_;
    BvhResource& out_;
};

// What a part adds to the tree, counted instead of written: its nodes, numbered as Builder's part numbers them (node 0
// is the stand-in), its quads, the first quad of its last leaf (its largest leaf ref), and how many levels of nodes
// it hangs below its parent. With these the refusals fall exactly where Builder's do.
struct CountedPart {
    std::size_t nodes = 1;
    std::size_t quads = 0;
    std::size_t last_first_quad = 0;
    std::size_t depth = 0;
    Status      status;
};

// Builder's walk with every write replaced by a count.
class Counter : Splitter {
public:
    explicit Counter(std::span<const BvhTriangle> slots)
        : Splitter(slots), leaf_early_(perf::mutant("of6-depth-count-leaf-early")) {}

    Result<std::size_t> run() {
        const Range root = measure(0, prims_.size());
        const Split root_split = find_split(root);
        if (is_leaf(root, root_split)) return Result<std::size_t>(std::size_t{1});   // the root over one leaf
        const std::size_t mid = apply(root, root_split);
        const auto one_pass = [this](std::size_t begin, std::size_t end) { return grow(begin, end); };
        const std::array<Lane<CountedPart>, 2> lanes = lanes_of<CountedPart>(root.begin, mid, root.end, one_pass);
        Totals totals;
        Status status = add(lanes[0], 1, totals);
        if (status.ok()) status = add(lanes[1], 1, totals);
        if (!status.ok()) {
            return Result<std::size_t>(std::vector<Diagnostic>(status.diagnostics().begin(), status.diagnostics().end()));
        }
        return Result<std::size_t>(totals.deepest);
    }

private:
    // The tree so far, as Builder's out_ would hold it: nodes, quads, and the deepest node (the root is 1).
    struct Totals {
        std::size_t nodes = 1;
        std::size_t quads = 0;
        std::size_t deepest = 1;
    };

    struct Task {
        std::size_t begin, end;
        std::size_t depth;   // of the node the range hangs from, counted below the part's stand-in
    };

    CountedPart grow(std::size_t begin, std::size_t end) {
        CountedPart part;
        std::vector<Task> tasks{{begin, end, 0}};
        while (!tasks.empty()) {
            const Task t = tasks.back();
            tasks.pop_back();
            const Range r = measure(t.begin, t.end);
            const Split s = find_split(r);
            if (is_leaf(r, s) || (leaf_early_ && r.size() <= 2 * kMaxLeafTriangles)) {
                if (part.quads > kMaxFirstQuad) {
                    part.status = refuse_quads();
                    return part;
                }
                part.last_first_quad = part.quads;
                part.quads += blocks(r.size());
                continue;
            }
            if (part.nodes >= kMaxNodes) {
                part.status = refuse_nodes();
                return part;
            }
            ++part.nodes;
            part.depth = std::max(part.depth, t.depth + 1);
            const std::size_t m = apply(r, s);
            tasks.push_back({m, t.end, t.depth + 1});
            tasks.push_back({t.begin, m, t.depth + 1});
        }
        return part;
    }

    // Builder's emit and stitch: the same checks, in the same order, on the counts.
    static Status add(const Lane<CountedPart>& lane, std::size_t parent_depth, Totals& totals) {
        if (lane.halves != nullptr) {
            if (totals.nodes >= kMaxNodes) return refuse_nodes();
            ++totals.nodes;
            totals.deepest = std::max(totals.deepest, parent_depth + 1);
            if (Status left = add((*lane.halves)[0], parent_depth + 1, totals); !left.ok()) return left;
            return add((*lane.halves)[1], parent_depth + 1, totals);
        }
        const CountedPart& part = lane.part;
        if (!part.status.ok()) return part.status;
        const std::size_t node_base = totals.nodes - 1;
        if (part.nodes > 1 && node_base + part.nodes - 1 >= kMaxNodes) return refuse_nodes();
        if (part.last_first_quad + totals.quads > kMaxFirstQuad) return refuse_quads();
        totals.nodes += part.nodes - 1;
        totals.quads += part.quads;
        totals.deepest = std::max(totals.deepest, parent_depth + part.depth);
        return {};
    }

    bool leaf_early_;   // of6-depth-count-leaf-early: a range two leaves could hold is counted as a leaf
};

// Slab test, with the zero-direction case handled explicitly: dividing by zero makes a NaN when the
// origin lies on a slab plane, and a NaN comparison would silently drop the branch.
bool slab(Vec3 lo, Vec3 hi, Vec3 o, Vec3 d, f32 t_max, f32& t_enter) noexcept {
    f32 tmin = 0.f, tmax = t_max;
    for (int a = 0; a < 3; ++a) {
        const f32 da = axis_of(d, a), oa = axis_of(o, a), la = axis_of(lo, a), ha = axis_of(hi, a);
        if (da == 0.f) {
            if (oa < la || oa > ha) return false;
            continue;
        }
        f32 t0 = (la - oa) / da, t1 = (ha - oa) / da;
        if (t0 > t1) std::swap(t0, t1);
        tmin = std::max(tmin, t0);
        tmax = std::min(tmax, t1);
        if (tmin > tmax) return false;
    }
    t_enter = tmin;
    return true;
}

// Moller-Trumbore on the stored edges (edge1 = v1 - v0 = -e1, edge2 = e2), double-sided.
bool intersect(const BvhTriangle& tri, Vec3 o, Vec3 d, f32 t_max, f32& t_out) noexcept {
    const Vec3 edge1{-tri.e1.x, -tri.e1.y, -tri.e1.z};
    const Vec3 p = cross(d, tri.e2);
    const f32 det = dot(edge1, p);
    if (std::fabs(det) < 1e-12f) return false;
    const f32 inv = 1.f / det;
    const Vec3 tv = sub(o, tri.v0);
    const f32 u = dot(tv, p) * inv;
    if (u < 0.f || u > 1.f) return false;
    const Vec3 q = cross(tv, edge1);
    const f32 v = dot(d, q) * inv;
    if (v < 0.f || u + v > 1.f) return false;
    const f32 t = dot(tri.e2, q) * inv;
    if (!(t > 0.f) || t > t_max) return false;
    t_out = t;
    return true;
}

}  // namespace

bool BvhTriangle::is_padding() const noexcept {
    return e1.x == 0.f && e1.y == 0.f && e1.z == 0.f && e2.x == 0.f && e2.y == 0.f && e2.z == 0.f;
}

Result<BvhResource> decode_bvh_resource(std::span<const u8> bytes) {
    if (bytes.size() < kBvhHeaderBytes) {
        return refuse<BvhResource>("BVH.SHORT", "a CBVH is at least 80 bytes; this one is " + std::to_string(bytes.size()));
    }
    const u64 a_bytes = rd_u64(bytes, 8);
    const u64 b_bytes = rd_u64(bytes, 40);
    if (a_bytes > bytes.size() || b_bytes > bytes.size() || kBvhHeaderBytes + a_bytes + b_bytes != bytes.size()) {
        return refuse<BvhResource>("BVH.CLOSURE", "80 + |A| + |B| is not the file size " + std::to_string(bytes.size()));
    }
    if (a_bytes % kBvhQuadBytes != 0 || b_bytes % kBvhNodeBytes != 0) {
        return refuse<BvhResource>("BVH.STRIDE", "block A must be whole 224-byte quads and block B whole 64-byte nodes");
    }
    // Every header byte other than the two sizes is fixed on stock; refusing a different one keeps
    // the encoder's derived header honest.
    if (!std::ranges::equal(bytes.first(kBvhHeaderBytes), header_for(a_bytes, b_bytes))) {
        return refuse<BvhResource>("BVH.HEADER", "the header differs from the stock form in a byte other than the block sizes");
    }

    BvhResource out;
    const std::size_t quads = a_bytes / kBvhQuadBytes;
    out.triangles.resize(quads * 4);
    for (std::size_t q = 0; q < quads; ++q) {
        const std::size_t base = kBvhHeaderBytes + q * kBvhQuadBytes;
        for (std::size_t lane = 0; lane < 4; ++lane) {
            f32 row[12];
            for (std::size_t r = 0; r < 12; ++r) row[r] = rd_f32(bytes, base + r * 16 + lane * 4);
            BvhTriangle& t = out.triangles[q * 4 + lane];
            t.v0 = {row[0], row[1], row[2]};
            t.e1 = {row[3], row[4], row[5]};
            t.e2 = {row[6], row[7], row[8]};
            t.ng = {row[9], row[10], row[11]};
            t.geom_id = rd_u32(bytes, base + 12 * 16 + lane * 4);
            t.prim_id = rd_u32(bytes, base + 13 * 16 + lane * 4);
        }
    }
    const std::size_t node_count = b_bytes / kBvhNodeBytes;
    out.nodes.resize(node_count);
    for (std::size_t i = 0; i < node_count; ++i) {
        const std::size_t o = kBvhHeaderBytes + a_bytes + i * kBvhNodeBytes;
        f32 box[12];
        for (std::size_t k = 0; k < 12; ++k) box[k] = rd_f32(bytes, o + k * 4);
        BvhNode& n = out.nodes[i];
        n.lo[0] = {box[0], box[4], box[8]};
        n.lo[1] = {box[1], box[5], box[9]};
        n.hi[0] = {box[2], box[6], box[10]};
        n.hi[1] = {box[3], box[7], box[11]};
        n.child[0] = rd_u32(bytes, o + 48);
        n.child[1] = rd_u32(bytes, o + 52);
        n.unused[0] = rd_u32(bytes, o + 56);
        n.unused[1] = rd_u32(bytes, o + 60);
    }
    return Result<BvhResource>(std::move(out));
}

Result<std::vector<u8>> encode_bvh_resource(const BvhResource& res) {
    if (res.triangles.size() % 4 != 0) {
        return refuse<std::vector<u8>>("BVH.ENCODE.QUADS", "block A holds " + std::to_string(res.triangles.size())
                                                               + " slots, not a whole number of quads");
    }
    const u64 a_bytes = res.triangles.size() / 4 * kBvhQuadBytes;
    const u64 b_bytes = res.nodes.size() * kBvhNodeBytes;
    std::vector<u8> out = header_for(a_bytes, b_bytes);
    out.resize(kBvhHeaderBytes + a_bytes + b_bytes);

    for (std::size_t i = 0; i < res.triangles.size(); ++i) {
        const BvhTriangle& t = res.triangles[i];
        const std::size_t base = kBvhHeaderBytes + i / 4 * kBvhQuadBytes + i % 4 * 4;
        const f32 row[12] = {t.v0.x, t.v0.y, t.v0.z, t.e1.x, t.e1.y, t.e1.z,
                             t.e2.x, t.e2.y, t.e2.z, t.ng.x, t.ng.y, t.ng.z};
        for (std::size_t r = 0; r < 12; ++r) wr(out, base + r * 16, &row[r], 4);
        wr(out, base + 12 * 16, &t.geom_id, 4);
        wr(out, base + 13 * 16, &t.prim_id, 4);
    }
    for (std::size_t i = 0; i < res.nodes.size(); ++i) {
        const BvhNode& n = res.nodes[i];
        const std::size_t o = kBvhHeaderBytes + a_bytes + i * kBvhNodeBytes;
        const f32 box[12] = {n.lo[0].x, n.lo[1].x, n.hi[0].x, n.hi[1].x, n.lo[0].y, n.lo[1].y,
                             n.hi[0].y, n.hi[1].y, n.lo[0].z, n.lo[1].z, n.hi[0].z, n.hi[1].z};
        wr(out, o, box, sizeof box);
        wr(out, o + 48, n.child, 8);
        wr(out, o + 56, n.unused, 8);
    }
    return Result<std::vector<u8>>(std::move(out));
}

BvhTriangle to_bvh_triangle(const CollisionTriangle& t) noexcept {
    BvhTriangle s;
    s.v0 = t.v0;
    s.e1 = sub(t.v0, t.v1);
    s.e2 = sub(t.v2, t.v0);
    s.ng = cross(s.e1, s.e2);   // the operand order stock uses: Ng is bit-equal on 32/32 levels
    s.geom_id = t.geom_id;
    s.prim_id = t.prim_id;
    return s;
}

std::vector<BvhTriangle> live_triangles(const BvhResource& res) {
    std::vector<BvhTriangle> out;
    out.reserve(res.triangles.size());
    for (const BvhTriangle& t : res.triangles) {
        if (!t.is_padding()) out.push_back(t);
    }
    return out;
}

std::vector<CollisionTriangle> collision_triangles(const BvhResource& res) {
    std::vector<CollisionTriangle> out;
    out.reserve(res.triangles.size());
    for (const BvhTriangle& t : res.triangles) {
        if (!t.is_padding()) out.push_back({t.v0, t.v1(), t.v2(), t.geom_id, t.prim_id});
    }
    return out;
}

void set_bvh_slices(std::size_t slices) noexcept { g_forced_slices.store(slices, std::memory_order_relaxed); }

Result<BvhResource> build_bvh(std::span<const BvhTriangle> triangles) {
    BvhResource out;
    std::vector<BvhTriangle> slots;
    slots.reserve(triangles.size());
    for (const BvhTriangle& t : triangles) {
        if (!t.is_padding()) slots.push_back(t);
    }
    if (slots.empty()) return Result<BvhResource>(std::move(out));
    out.triangles.reserve(slots.size() + slots.size() / 2);
    Builder builder(slots, out);
    if (Status r = builder.run(); !r.ok()) {
        return Result<BvhResource>(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end()));
    }
    return Result<BvhResource>(std::move(out));
}

Result<std::size_t> bvh_depth(std::span<const BvhTriangle> triangles) {
    const bool has_padding = std::any_of(triangles.begin(), triangles.end(), [](const BvhTriangle& t) { return t.is_padding(); });
    std::vector<BvhTriangle> live;
    if (has_padding) {
        live.reserve(triangles.size());
        for (const BvhTriangle& t : triangles) {
            if (!t.is_padding()) live.push_back(t);
        }
    }
    const std::span<const BvhTriangle> slots = has_padding ? std::span<const BvhTriangle>(live) : triangles;
    if (slots.empty()) return Result<std::size_t>(std::size_t{0});
    return Counter(slots).run();
}

Result<BvhResource> build_bvh(std::span<const CollisionTriangle> triangles) {
    std::vector<BvhTriangle> slots(triangles.size());
    for (std::size_t i = 0; i < triangles.size(); ++i) slots[i] = to_bvh_triangle(triangles[i]);
    return build_bvh(std::span<const BvhTriangle>(slots));
}

BvhHit trace_bvh(const BvhResource& res, Vec3 o, Vec3 d, f32 t_max) {
    BvhHit best;
    if (res.nodes.empty()) return best;
    f32 t_best = t_max;
    std::vector<u32> stack;
    stack.reserve(64);
    stack.push_back(0u);
    while (!stack.empty()) {
        const u32 ref = stack.back();
        stack.pop_back();
        if ((ref & kBvhLeafBit) != 0u) {
            const u32 payload = ref & ~kBvhLeafBit;
            const std::size_t first = static_cast<std::size_t>(payload >> 5) * 4;
            const std::size_t end = std::min(res.triangles.size(), first + static_cast<std::size_t>(payload & 31u) * 4);
            for (std::size_t s = first; s < end; ++s) {
                f32 t{};
                // Padding lanes have zero edges and fail the determinant test.
                if (intersect(res.triangles[s], o, d, t_best, t) && (!best.hit || t < best.t)) {
                    t_best = t;
                    best = {true, t, res.triangles[s].geom_id, res.triangles[s].prim_id};
                }
            }
            continue;
        }
        const std::size_t ni = ref / 8;
        if (ni >= res.nodes.size()) continue;
        const BvhNode& n = res.nodes[ni];
        f32 t0{}, t1{};
        const bool h0 = slab(n.lo[0], n.hi[0], o, d, t_best, t0);
        const bool h1 = slab(n.lo[1], n.hi[1], o, d, t_best, t1);
        // Nearer child popped first, so its hit tightens t_best before the far subtree is walked.
        if (h0 && h1) {
            stack.push_back(t0 <= t1 ? n.child[1] : n.child[0]);
            stack.push_back(t0 <= t1 ? n.child[0] : n.child[1]);
        } else if (h0) {
            stack.push_back(n.child[0]);
        } else if (h1) {
            stack.push_back(n.child[1]);
        }
    }
    return best;
}

}  // namespace echo::codecs

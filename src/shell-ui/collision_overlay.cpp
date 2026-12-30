#include <ui/collision_overlay.hpp>
#include <ui/app_jobs.hpp>
#include <ui/collision_caches.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iterator>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include <echo/codecs/surface_grab.hpp>
#include <echo/foundation/parallel_ranges.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/physics_resource.hpp>
#include <echo/mcp/main_queue.hpp>
#include <ui/controller.hpp>

namespace echo::ui {
namespace {

OverlayFault g_fault = OverlayFault::None;

constexpr std::size_t kCoverRing = 4;

struct SignalOnExit {   // by return or by throw
    std::promise<void>& done;
    ~SignalOnExit() { done.set_value(); }
};

constexpr f32 kHandlePixels = 7.f;
constexpr int kRingSegments = 48;

Vec3 sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 scale(Vec3 a, f32 s) { return {a.x * s, a.y * s, a.z * s}; }
f32  dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
f32  length(Vec3 a) { return std::sqrt(dot(a, a)); }

u64 mix(u64 h, u64 v) { return h ^ (v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2)); }

u64 corner_key(Vec3 p) {   // millimetre grid: a shared edge drawn once
    u64 h = 0;
    for (const f32 c : {p.x, p.y, p.z}) h = mix(h, static_cast<u64>(static_cast<long long>(std::lround(c * 1000.f))));
    return h;
}

// The same triangle in any corner order, to the millimetre: a rebuilt body may start a triangle at another corner.
u64 triangle_key(const codecs::Triangle& t) {
    std::array<u64, 3> corners{corner_key(t[0]), corner_key(t[1]), corner_key(t[2])};
    std::sort(corners.begin(), corners.end());
    return mix(mix(mix(0, corners[0]), corners[1]), corners[2]);
}

std::optional<f32> ray_triangle(const inspect::Ray& ray, const codecs::Triangle& t) {   // two-sided
    const Vec3 e1 = sub(t[1], t[0]), e2 = sub(t[2], t[0]);
    const Vec3 p = cross(ray.dir, e2);
    const f32  det = dot(e1, p);
    if (std::fabs(det) < 1e-12f) return std::nullopt;
    const f32  inv = 1.f / det;
    const Vec3 s = sub(ray.origin, t[0]);
    const f32  u = dot(s, p) * inv;
    if (u < 0.f || u > 1.f) return std::nullopt;
    const Vec3 q = cross(s, e1);
    const f32  v = dot(ray.dir, q) * inv;
    if (v < 0.f || u + v > 1.f) return std::nullopt;
    const f32 along = dot(e2, q) * inv;
    return along > 0.f ? std::optional<f32>(along) : std::nullopt;
}

Obb to_obb(const inspect::BoxValue& v) {
    Obb box;
    box.pos = v.centre;
    box.rot = v.rot;
    box.half = v.half;
    return box;
}

bool same_box(const Obb& a, const Obb& b) {
    return a.pos.x == b.pos.x && a.pos.y == b.pos.y && a.pos.z == b.pos.z && a.half.x == b.half.x && a.half.y == b.half.y &&
           a.half.z == b.half.z && a.rot.x == b.rot.x && a.rot.y == b.rot.y && a.rot.z == b.rot.z && a.rot.w == b.rot.w;
}

Vec3 axis_of(const Obb& box, int axis) {
    const Vec3 unit_axis{axis == 0 ? 1.f : 0.f, axis == 1 ? 1.f : 0.f, axis == 2 ? 1.f : 0.f};
    return inspect::rotate(box.rot, unit_axis);
}

f32 half_of(const Obb& box, int axis) { return axis == 0 ? box.half.x : axis == 1 ? box.half.y : box.half.z; }

// Turns +Z onto `normal` by the shortest arc, so a panel facing a level camera stays upright.
Quat facing(Vec3 normal) {
    const Vec3 z{0.f, 0.f, 1.f};
    const Vec3 axis = cross(z, normal);
    const f32  s = length(axis);
    if (s < 1e-5f) return normal.z >= 0.f ? Quat{} : inspect::quat_axis_angle({1.f, 0.f, 0.f}, 3.14159265f);
    return inspect::quat_axis_angle(scale(axis, 1.f / s), std::atan2(s, dot(z, normal)));
}

}  // namespace

void set_overlay_fault(OverlayFault fault) noexcept { g_fault = fault; }
OverlayFault overlay_fault() noexcept { return g_fault; }

struct CollisionOverlay::Drawn {
    using Chunk = std::shared_ptr<const std::vector<codecs::Triangle>>;
    struct Block {   // one batch at one instance
        u32 instance{};
        u32 first_index{}, end_index{};
        i32 base_vertex{};
        u32 first_triangle{};
        friend bool operator==(const Block&, const Block&) = default;
    };
    bool                             laid_out{};   // from a mesh: the blocks say which instance drew each triangle
    u64                              geometry{};
    std::vector<Block>               blocks;
    std::vector<std::array<f32, 12>> worlds;       // per instance, as placed
    // Laid out: each block's triangles, shared with the surface before until its instance moves. Else one chunk.
    std::vector<Chunk>               chunks;

    bool same_layout(const Drawn& o) const {
        return laid_out && o.laid_out && geometry == o.geometry && worlds.size() == o.worlds.size() && blocks == o.blocks;
    }
    bool moved(const Drawn& o, u32 instance) const {
        return std::memcmp(worlds[instance].data(), o.worlds[instance].data(), sizeof worlds[instance]) != 0;
    }
    const std::vector<codecs::Triangle>& of(const Block& b) const { return *chunks[static_cast<std::size_t>(&b - blocks.data())]; }
    std::vector<codecs::Triangle> flat() const {   // in render_surface's order
        std::size_t count = 0;
        for (const Chunk& c : chunks) count += c->size();
        std::vector<codecs::Triangle> out;
        out.reserve(count);
        for (const Chunk& c : chunks) out.insert(out.end(), c->begin(), c->end());
        return out;
    }
};

struct CollisionOverlay::Shipped {
    std::shared_ptr<const ShippedCollision> collision;
    bool                    exported{};   // the export ships a modelled collision: the view draws it
    std::unordered_set<u64> keys;         // triangle_key of each shipped triangle, when exported
    std::string             basis;
};

struct CollisionOverlay::Built {
    Key                                                      key;
    std::shared_ptr<const EditorController::CollisionDecode> decode;
    std::vector<OverlayItem>                                 items;
    std::vector<u64>                                         withheld;
    std::shared_ptr<const render::CollisionView>             view;
    std::shared_ptr<const std::vector<f32>>                  cover;
    std::shared_ptr<const CoverSignature>                    signature;   // of `surface`, when the job measured or matched it
    std::shared_ptr<const Drawn>                             surface;
    std::shared_ptr<const Shipped>                           shipped;
    std::shared_ptr<const CollisionRead>                     read;
    SlabCounts                                               counts;
    GrabCounts                                               grab;
    std::string                                              basis;
};

struct CollisionOverlay::Replaced {
    std::shared_ptr<const std::vector<OverlayItem>> items;
    std::vector<u64>                         withheld;
    std::vector<std::shared_ptr<const void>> held;
};

namespace {

u32 rgba(u32 r, u32 g, u32 b, u32 a) { return r | g << 8 | b << 16 | a << 24; }

struct TintColours { u32 fill; u32 wire; };
TintColours colours_of(OverlayTint tint) {
    switch (tint) {
        case OverlayTint::Slab:   return {rgba(255, 150, 40, 70), rgba(255, 150, 40, 230)};
        case OverlayTint::Edited: return {rgba(255, 225, 70, 80), rgba(255, 225, 70, 240)};
        case OverlayTint::Placed: return {rgba(80, 225, 125, 80), rgba(80, 225, 125, 240)};
        default:                  return {rgba(120, 170, 230, 40), rgba(120, 170, 230, 110)};
    }
}

TintColours grab_colours(codecs::GrabClass grab) {
    switch (grab) {
        case codecs::GrabClass::Grabbable: return {rgba(70, 215, 110, 70), rgba(70, 215, 110, 200)};
        case codecs::GrabClass::PushOnly:  return {rgba(255, 165, 40, 80), rgba(255, 165, 40, 220)};
        default:                           return {rgba(235, 75, 75, 80), rgba(235, 75, 75, 220)};
    }
}

void count_grab(CollisionOverlay::GrabCounts& counts, codecs::GrabClass grab) {
    switch (grab) {
        case codecs::GrabClass::Grabbable: ++counts.grabbable; break;
        case codecs::GrabClass::PushOnly:  ++counts.push_only; break;
        default:                           ++counts.pass_through; break;
    }
}

// The export's own test (collision_stage has_area): a record's triangle without it never reaches the solver.
bool has_area(const codecs::Triangle& t) {
    const double ux = t[1].x - t[0].x, uy = t[1].y - t[0].y, uz = t[1].z - t[0].z;
    const double vx = t[2].x - t[0].x, vy = t[2].y - t[0].y, vz = t[2].z - t[0].z;
    const double nx = uy * vz - uz * vy, ny = uz * vx - ux * vz, nz = ux * vy - uy * vx;
    return nx * nx + ny * ny + nz * nz > 1e-12;
}

std::vector<codecs::Triangle> record_triangles(const codecs::SmoothingCollision& record) {
    std::vector<codecs::Triangle> triangles = codecs::smoothing_triangles(record);
    std::erase_if(triangles, [](const codecs::Triangle& t) { return !has_area(t); });
    return triangles;
}

void add_fill(std::vector<render::GizmoWireVertex>& fill, const codecs::Triangle& t, u32 colour) {
    for (const Vec3& p : t) fill.push_back({{p.x, p.y, p.z}, colour, 0});
}

void add_edges(std::vector<render::GizmoWireVertex>& wire, std::unordered_set<u64>& seen, const codecs::Triangle& t, u32 colour,
               u32 flags) {
    for (int i = 0; i < 3; ++i) {
        const Vec3& a = t[i];
        const Vec3& b = t[(i + 1) % 3];
        const u64   ka = corner_key(a), kb = corner_key(b);
        if (ka == kb || !seen.insert(mix(std::min(ka, kb), std::max(ka, kb))).second) continue;
        wire.push_back({{a.x, a.y, a.z}, colour, flags});
        wire.push_back({{b.x, b.y, b.z}, colour, flags});
    }
}

// `shipped` given: the plain collision is what the export ships (`shipped_keys` its triangle keys), and an unedited
// stock slab none of whose triangles ships is not offered (a blank map's or a deleted backdrop piece's). Edited slabs
// and placed shapes stay offered so their edits can be seen and undone. `shipped_filters` runs beside `shipped`; `grab`
// tints by grab class, and once the level exports a triangle that ships is classed by the words it ships with.
void build(const EditorController::CollisionDecode& decode, const std::vector<codecs::SmoothingCollision>& records,
           const std::vector<f32>& cover, const std::vector<codecs::Triangle>* shipped, const std::unordered_set<u64>* shipped_keys,
           const std::vector<codecs::BodyFilter>* shipped_filters, bool grab, CollisionOverlay::Built& out) {
    std::unordered_map<u64, std::size_t> shipped_index;   // grab view only: triangle_key -> its index in `shipped`
    if (grab && shipped != nullptr && shipped_filters != nullptr) {
        shipped_index.reserve(shipped->size() * 2);
        for (std::size_t i = 0; i < shipped->size(); ++i) shipped_index.emplace(triangle_key((*shipped)[i]), i);
    }
    const auto grab_of = [&](const codecs::Triangle& t, codecs::GrabClass fallback) {
        const auto at = shipped_index.find(triangle_key(t));
        return at != shipped_index.end() && at->second < shipped_filters->size() ? codecs::grab_class((*shipped_filters)[at->second])
                                                                                 : fallback;
    };
    const auto ships = [&](const std::vector<codecs::Triangle>& triangles) {
        return std::ranges::any_of(triangles, [&](const codecs::Triangle& t) { return shipped_keys->contains(triangle_key(t)); });
    };
    std::unordered_map<u64, const codecs::SmoothingCollision*> record_of;
    for (const codecs::SmoothingCollision& record : records) record_of.emplace(record.key, &record);

    // Each slab is decided alone, so contiguous ranges run in parallel and are joined in slab order: the same items,
    // withheld keys and counts, in the same order, as one pass.
    struct SlabRange {
        CollisionOverlay::SlabCounts counts;
        std::vector<u64>         withheld;
        std::vector<OverlayItem> items;
        std::vector<u64>         triangle_keys;
    };
    const unsigned         threads = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
    std::vector<SlabRange> ranges(foundation::range_count(decode.slabs.size(), threads));
    foundation::parallel_ranges(decode.slabs.size(), threads, [&](std::size_t r, std::size_t begin, std::size_t end) {
        SlabRange& range = ranges[r];
        for (std::size_t i = begin; i < end; ++i) {
            const codecs::CollisionSlab&      slab = decode.slabs[i];
            const auto                        found = record_of.find(slab.key);
            const codecs::SmoothingCollision* record = found != record_of.end() ? found->second : nullptr;
            // A slab the Document already edited stays a slab whatever lies under it, so its edit can be seen and undone.
            if (record == nullptr && cover[i] >= kVisibleSlabShare) {
                ++range.counts.visible;
                continue;
            }
            for (const codecs::Triangle& t : slab.triangles) range.triangle_keys.push_back(triangle_key(t));
            if (shipped != nullptr && (record == nullptr || codecs::untouched(*record)) && !ships(slab.triangles)) continue;
            ++range.counts.invisible;
            if (record != nullptr && record->deleted) {
                range.withheld.push_back(slab.key);
                continue;
            }
            OverlayItem item;
            item.key = slab.key;
            item.edited = record != nullptr && !codecs::untouched(*record);
            item.box = record != nullptr ? record->box : slab.box;
            item.triangles = record != nullptr ? record_triangles(*record) : slab.triangles;
            item.filter = record != nullptr ? record->filter : slab.filter;
            range.items.push_back(std::move(item));
        }
    });
    if (perf::mutant("of6-build-ranges-reversed")) std::reverse(ranges.begin(), ranges.end());
    std::size_t triangle_count = 0;
    for (const SlabRange& range : ranges) triangle_count += range.triangle_keys.size();
    std::unordered_set<u64> slab_triangles;
    slab_triangles.reserve(triangle_count);
    for (SlabRange& range : ranges) {
        out.counts.visible += range.counts.visible;
        out.counts.invisible += range.counts.invisible;
        out.withheld.insert(out.withheld.end(), range.withheld.begin(), range.withheld.end());
        std::move(range.items.begin(), range.items.end(), std::back_inserter(out.items));
        slab_triangles.insert(range.triangle_keys.begin(), range.triangle_keys.end());
    }
    for (const codecs::SmoothingCollision& record : records) {
        if (record.kind == codecs::SmoothingKind::Slab || record.deleted) continue;
        OverlayItem item;
        item.key = record.key;
        item.kind = record.kind;
        item.edited = true;
        item.box = record.box;
        item.triangles = record_triangles(record);
        item.filter = record.filter;
        out.items.push_back(std::move(item));
    }
    std::sort(out.items.begin(), out.items.end(), [](const OverlayItem& a, const OverlayItem& b) { return a.key < b.key; });

    auto view = std::make_shared<render::CollisionView>();
    view->fill.reserve(decode.solver.size() * 3);
    view->wire.reserve(decode.solver.size() * 4);
    std::unordered_set<u64> seen;
    seen.reserve(decode.solver.size() * 2);
    for (const OverlayItem& item : out.items) {
        const OverlayTint tint = item.kind != codecs::SmoothingKind::Slab ? OverlayTint::Placed
                                 : item.edited                            ? OverlayTint::Edited
                                                                          : OverlayTint::Slab;
        const TintColours       item_colours = colours_of(tint);
        const codecs::GrabClass item_grab = codecs::grab_class(item.filter);
        for (const codecs::Triangle& t : item.triangles) {
            const codecs::GrabClass triangle_grab = grab ? grab_of(t, item_grab) : item_grab;
            const TintColours       colours = grab ? grab_colours(triangle_grab) : item_colours;
            add_fill(view->fill, t, colours.fill);
            add_edges(view->wire, seen, t, colours.wire, render::kWireXray);
            if (grab) count_grab(out.grab, triangle_grab);
        }
    }
    view->wire_xray = static_cast<u32>(view->wire.size());
    const TintColours plain = colours_of(OverlayTint::Collision);
    const auto        add_plain = [&](const codecs::Triangle& t, const codecs::BodyFilter& filter) {
        if (slab_triangles.contains(triangle_key(t))) return;
        const codecs::GrabClass triangle_grab = codecs::grab_class(filter);
        const TintColours       colours = grab ? grab_colours(triangle_grab) : plain;
        add_fill(view->fill, t, colours.fill);
        add_edges(view->wire, seen, t, colours.wire, 0);
        if (grab) count_grab(out.grab, triangle_grab);
    };
    if (shipped != nullptr) {
        for (const OverlayItem& item : out.items)
            for (const codecs::Triangle& t : item.triangles) slab_triangles.insert(triangle_key(t));
        const codecs::BodyFilter unknown{};
        for (std::size_t i = 0; i < shipped->size(); ++i)
            add_plain((*shipped)[i], shipped_filters != nullptr && i < shipped_filters->size() ? (*shipped_filters)[i] : unknown);
    } else {
        for (const codecs::SolverTriangle& t : decode.solver) add_plain(t.corners, t.filter);
    }
    out.view = std::move(view);
}

}  // namespace

namespace {

using Drawn = CollisionOverlay::Drawn;

// Where each (batch, instance) of `mesh` lands in render_surface's order, and each instance's world; no triangles yet.
Drawn drawn_layout(const render::MeshScene& mesh, u64 geometry) {
    Drawn out;
    out.laid_out = true;
    out.geometry = geometry;
    out.worlds.resize(mesh.instances.size());
    for (std::size_t i = 0; i < mesh.instances.size(); ++i) std::memcpy(out.worlds[i].data(), mesh.instances[i].world, sizeof out.worlds[i]);
    u32 triangles = 0;
    for (const render::MeshBatch& batch : mesh.batches) {
        if (batch.skinned) continue;
        const u32 end = batch.first_index + batch.index_count - batch.index_count % 3;
        for (u32 k = 0; k < batch.instance_count; ++k) {
            out.blocks.push_back({batch.first_instance + k, batch.first_index, end, batch.base_vertex, triangles});
            triangles += (end - batch.first_index) / 3;
        }
    }
    return out;
}

u32 block_size(const Drawn::Block& b) { return (b.end_index - b.first_index) / 3; }

void place(const render::MeshScene& mesh, const Drawn::Block& block, codecs::Triangle* out) {
    const f32* w = mesh.instances[block.instance].world;
    const auto at = [&](u32 index) {
        const f32* v = mesh.vertices[static_cast<std::size_t>(static_cast<i64>(block.base_vertex) + mesh.indices[index])].pos;
        return Vec3{w[0] * v[0] + w[1] * v[1] + w[2] * v[2] + w[3], w[4] * v[0] + w[5] * v[1] + w[6] * v[2] + w[7],
                    w[8] * v[0] + w[9] * v[1] + w[10] * v[2] + w[11]};
    };
    for (u32 i = block.first_index; i < block.end_index; i += 3) *out++ = {at(i), at(i + 1), at(i + 2)};
}

Drawn::Chunk placed(const render::MeshScene& mesh, const Drawn::Block& block) {
    auto triangles = std::make_shared<std::vector<codecs::Triangle>>(block_size(block));
    place(mesh, block, triangles->data());
    return triangles;
}

static_assert(sizeof(codecs::Triangle) == 9 * sizeof(f32));
struct TriangleBitsHash {
    std::size_t operator()(const codecs::Triangle* t) const noexcept {
        std::array<u32, 9> bits;
        std::memcpy(bits.data(), t, sizeof bits);
        u64 h = 0;
        for (const u32 b : bits) h = mix(h, b);
        return static_cast<std::size_t>(h);
    }
};
struct SameTriangleBits {
    bool operator()(const codecs::Triangle* a, const codecs::Triangle* b) const noexcept { return std::memcmp(a, b, sizeof *a) == 0; }
};

// A block's triangles follow from its index range and world alone while the mesh's geometry stays.
struct BlockShape {
    u32                  first_index{}, end_index{};
    i32                  base_vertex{};
    std::array<u32, 12>  world{};
    friend bool operator==(const BlockShape&, const BlockShape&) = default;
};
struct BlockShapeHash {
    std::size_t operator()(const BlockShape& s) const noexcept {
        u64 h = mix(mix(mix(0, s.first_index), s.end_index), static_cast<u32>(s.base_vertex));
        for (const u32 w : s.world) h = mix(h, w);
        return static_cast<std::size_t>(h);
    }
};
BlockShape shape_of(const Drawn& d, const Drawn::Block& b) {
    BlockShape s{b.first_index, b.end_index, b.base_vertex, {}};
    std::memcpy(s.world.data(), d.worlds[b.instance].data(), sizeof s.world);
    return s;
}

}  // namespace

struct CollisionOverlay::CoverSignature {
    u64                     geometry{};
    std::vector<BlockShape> shapes;   // in block order
    friend bool operator==(const CoverSignature&, const CoverSignature&) = default;
};

namespace {

std::shared_ptr<const CollisionOverlay::CoverSignature> signature_of(const Drawn& d) {
    if (!d.laid_out) return nullptr;
    auto out = std::make_shared<CollisionOverlay::CoverSignature>();
    out->geometry = d.geometry;
    out->shapes.reserve(d.blocks.size());
    for (const Drawn::Block& b : d.blocks) out->shapes.push_back(shape_of(d, b));
    return out;
}

// The newest ring entry measured over the same stock slabs and an identical surface.
std::shared_ptr<const std::vector<f32>> ring_cover(const std::vector<CollisionOverlay::CoverEntry>& ring,
                                                   const EditorController::CollisionDecode* decode,
                                                   const CollisionOverlay::CoverSignature& signature, bool by_count) {
    for (auto it = ring.rbegin(); it != ring.rend(); ++it) {
        if (it->decode.get() != decode) continue;
        if (by_count ? it->signature->shapes.size() == signature.shapes.size() : *it->signature == signature) return it->cover;
    }
    return nullptr;
}

// The drawn triangles that left or joined between two surfaces. Over the same geometry (a move, an added or removed
// placement) the blocks are matched by shape, so only the blocks that moved, came or went are read; otherwise (a new
// level or asset) the two triangle sets are compared exactly.
// `drawn` is after.flat().
std::vector<codecs::Triangle> changed_triangles(const Drawn& before, const Drawn& after, const std::vector<codecs::Triangle>& drawn) {
    std::vector<codecs::Triangle> out;
    const auto add = [&](const Drawn& d, const Drawn::Block& b) { out.insert(out.end(), d.of(b).begin(), d.of(b).end()); };
    if (before.laid_out && after.laid_out && before.geometry == after.geometry) {
        std::unordered_map<BlockShape, std::vector<const Drawn::Block*>, BlockShapeHash> unmatched;
        unmatched.reserve(before.blocks.size());
        for (const Drawn::Block& b : before.blocks) unmatched[shape_of(before, b)].push_back(&b);
        for (const Drawn::Block& b : after.blocks) {
            const auto it = unmatched.find(shape_of(after, b));
            if (it == unmatched.end() || it->second.empty()) add(after, b);
            else it->second.pop_back();
        }
        for (const auto& [shape, blocks] : unmatched)
            for (const Drawn::Block* b : blocks) add(before, *b);
        return out;
    }
    using Set = std::unordered_set<const codecs::Triangle*, TriangleBitsHash, SameTriangleBits>;
    const auto set_of = [](const std::vector<codecs::Triangle>& triangles) {
        Set set(triangles.size() * 2);
        for (const codecs::Triangle& t : triangles) set.insert(&t);
        return set;
    };
    const std::vector<codecs::Triangle> drawn_before = before.flat();
    const Set had = set_of(drawn_before), has = set_of(drawn);
    for (const codecs::Triangle& t : drawn_before)
        if (!has.contains(&t)) out.push_back(t);
    for (const codecs::Triangle& t : drawn)
        if (!had.contains(&t)) out.push_back(t);
    return out;
}

}  // namespace

std::vector<codecs::Triangle> render_surface(const render::MeshScene& mesh) {
    const Drawn drawn = drawn_layout(mesh, 0);
    std::vector<codecs::Triangle> out(drawn.blocks.empty() ? 0 : drawn.blocks.back().first_triangle + block_size(drawn.blocks.back()));
    for (const Drawn::Block& b : drawn.blocks) place(mesh, b, out.data() + b.first_triangle);
    return out;
}

CollisionRead read_collision(const EditorController::CollisionBodies& bodies, std::shared_ptr<const EditorController::CollisionDecode> cached) {
    return read_collision(bodies.bvh, bodies.physics, std::move(cached));
}

CollisionRead read_collision(const model::OpaqueBody& bvh, const model::OpaqueBody& physics,
                             std::shared_ptr<const EditorController::CollisionDecode> cached) {
    CollisionRead read{std::move(cached), {}};
    if (read.decode == nullptr) {
        auto fresh = std::make_shared<EditorController::CollisionDecode>();
        fresh->slabs = codecs::level_slabs(bvh, physics);
        fresh->solver = codecs::level_solver_triangles(physics);
        read.decode = std::move(fresh);
    }
    const Result<codecs::BvhModel> model = codecs::bvh_model_from_body(bvh);
    if (model.has_value()) read.records = model.value().smoothing;
    codecs::adopt_unique_slab_keys(read.records, read.decode->slabs);
    return read;
}

std::vector<codecs::Triangle> collision_surface(const CollisionRead& read) {
    CollisionOverlay::Built built;
    build(*read.decode, read.records, std::vector<f32>(read.decode->slabs.size(), 0.f), nullptr, nullptr, nullptr, false, built);
    const std::vector<render::GizmoWireVertex>& fill = built.view->fill;
    const auto corner = [&](std::size_t i) { return Vec3{fill[i].pos[0], fill[i].pos[1], fill[i].pos[2]}; };
    std::vector<codecs::Triangle> out;
    out.reserve(fill.size() / 3);
    for (std::size_t i = 0; i + 2 < fill.size(); i += 3) out.push_back({corner(i), corner(i + 1), corner(i + 2)});
    return out;
}

ShippedCollision read_shipped_collision(const EditorController::ShippedCollisionInput& input) {
    const std::vector<codecs::Triangle> removed = removed_backdrop_triangles(input.corpus, input.level, *input.document);
    return shipped_collision(*input.document, removed);
}

std::string stock_basis(const ShippedCollision& shipped) {
    if (shipped.refusals.empty()) return {};
    return "stock collision: the export would ship none (" + shipped.refusals.front().code + ": " + shipped.refusals.front().message + ")";
}

namespace {

struct SharedShipped {
    u64         stack{};
    u64         generation{};
    u64         collision_revision{};
    u64         edits{};
    const void* source{};
    friend bool operator==(const SharedShipped&, const SharedShipped&) = default;
};

bool ready(const std::shared_future<std::shared_ptr<const ShippedCollision>>& result) {
    return result.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

bool threw(const std::shared_future<std::shared_ptr<const ShippedCollision>>& result) {
    if (!ready(result)) return false;
    try {
        result.get();
        return false;
    } catch (...) {
        return true;
    }
}

}  // namespace

std::shared_future<std::shared_ptr<const ShippedCollision>> shared_shipped_collision(
    const EditorController& c, const std::function<std::optional<EditorController::ShippedCollisionInput>()>& input) {
    static SharedShipped                                               held_key;
    static std::shared_future<std::shared_ptr<const ShippedCollision>> held;
    const SharedShipped key{c.session().is_open() ? c.session().commands().serial() : 0, c.document_generation(),
                            c.collision_revision(), overlay_fault() == OverlayFault::StaleShared ? 0 : c.edit_revision(),
                            c.collision_source()};
    // The last reference to a running std::async state blocks on destruction: one replaced while running waits here.
    static std::vector<std::shared_future<std::shared_ptr<const ShippedCollision>>> retired;
    std::erase_if(retired, ready);
    if (held.valid() && held_key == key && !threw(held)) return held;
    if (held.valid() && !ready(held)) retired.push_back(std::move(held));
    held = ui::app_async([in = input()]() mutable {
               const std::optional<EditorController::ShippedCollisionInput> copy = std::move(in);   // freed on return
               return std::make_shared<const ShippedCollision>(copy ? read_shipped_collision_cached(*copy) : ShippedCollision{});
           }).share();
    held_key = key;   // after the start: a thread that would not start leaves no older result under this key
    return held;
}

CollisionOverlay::CollisionOverlay() = default;

void CollisionOverlay::set_render_surface(std::shared_ptr<const std::vector<codecs::Triangle>> surface) {
    surface_changed_ = std::chrono::steady_clock::now();
    ++surface_serial_;
    if (surface == nullptr) {
        surface_ = nullptr;
        return;
    }
    auto drawn = std::make_shared<Drawn>();
    drawn->chunks.push_back(std::move(surface));
    surface_ = std::move(drawn);
}

void CollisionOverlay::follow_render_mesh(const render::MeshScene& mesh, u64 geometry_serial) {
    mcp::ScopedEditFollow edit_follow;
    Drawn next = drawn_layout(mesh, geometry_serial);
    next.chunks.resize(next.blocks.size());
    if (surface_ != nullptr && surface_->same_layout(next)) {
        bool any_moved = false;
        for (u32 i = 0; i < next.worlds.size() && !any_moved; ++i) any_moved = surface_->moved(next, i);
        if (!any_moved || g_fault == OverlayFault::IgnoreMoves) return;
        for (std::size_t k = 0; k < next.blocks.size(); ++k)
            next.chunks[k] = surface_->moved(next, next.blocks[k].instance) ? placed(mesh, next.blocks[k]) : surface_->chunks[k];
    } else {
        for (std::size_t k = 0; k < next.blocks.size(); ++k) next.chunks[k] = placed(mesh, next.blocks[k]);
    }
    surface_ = std::make_shared<const Drawn>(std::move(next));
    ++surface_serial_;
    surface_changed_ = std::chrono::steady_clock::now();
}

CollisionOverlay::Key CollisionOverlay::key_of(const EditorController& c) const {
    return {c.document_generation(), c.collision_revision(), c.collision_source(), surface_serial_, c.edit_revision(), grab_view_};
}

bool CollisionOverlay::items_current(const EditorController& c) const { return landed_ && *landed_ == key_of(c); }

std::string CollisionOverlay::bring_current(EditorController& c) {
    update(c, false);
    bool retried = false;
    while (!items_current(c)) {   // a build started for an earlier state lands first; the refresh then starts the current one
        if (job_.valid()) {
            wait(c);
        } else if (failed_ == key_of(c) && !retried) {   // a throw may be transient (memory, a thread that would not start)
            retried = true;
            launch(c);
            continue;
        } else {
            return error_.empty() ? std::string("the collision view could not be built for the current edit") : error_;
        }
        update(c, false);
    }
    return {};
}

// A build no older than the find: the current state's, or one launched at or after the first poll (every counter only
// rises), so a find waits for at most two builds under any edit cadence and never answers from before it arrived.
std::shared_ptr<const CollisionLanded> CollisionOverlay::accepted(const EditorController& c, const CollisionWait& w) const {
    if (!landed_ || landed_listing_ == nullptr) return nullptr;
    const Key& l = *landed_;
    const Key& since = *w.since;
    const bool since_first_poll = l.generation == since.generation && l.source == since.source &&
                                  l.collision_revision >= since.collision_revision && l.edits >= since.edits && l.surface >= since.surface;
    return since_first_poll || l == key_of(c) ? landed_listing_ : nullptr;
}

std::shared_future<void> CollisionOverlay::running_for(const EditorController& c) {
    if (!perf::mutant("of6-wait-requested-key") || key_ == key_of(c)) return job_done_;
    auto ticket = std::make_shared<std::promise<void>>();
    tickets_.emplace_back(key_of(c), ticket);
    return ticket->get_future().share();
}

CollisionPoll CollisionOverlay::poll_current(EditorController& c, CollisionWait& w) {
    if (!w.since || w.since->generation != c.document_generation()) w.since = key_of(c);
    if (perf::mutant("of6-poll-blocks")) wait(c);
    // The job resolves job_done_ as its body exits, just before its future holds the result: get() waits on no work.
    if (job_.valid() && ((job_done_.valid() && job_done_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) ||
                         job_.wait_for(std::chrono::seconds(0)) == std::future_status::ready))
        take(c);
    if (std::shared_ptr<const CollisionLanded> landed = accepted(c, w)) return {.landed = std::move(landed)};
    if (job_.valid()) return {.running = running_for(c)};
    for (;;) {   // a throw may be transient (memory, a thread that would not start): the current state is tried twice
        if (failed_ == key_of(c)) {
            if (w.retried) return {.error = error_.empty() ? std::string("the collision view could not be built for the current edit") : error_};
            w.retried = true;
        }
        try {
            launch(c);
            break;
        } catch (const std::system_error& e) {
            failed_ = key_;
            error_ = std::string("The collision view could not be built: ") + e.what();
        }
    }
    // A level without collision adopts in launch and starts no job.
    if (std::shared_ptr<const CollisionLanded> landed = accepted(c, w)) return {.landed = std::move(landed)};
    return {.running = running_for(c)};
}

CollisionOverlay& level_collision_overlay() {
    static CollisionOverlay overlay;
    return overlay;
}

CollisionOverlay::~CollisionOverlay() {
    if (job_.valid()) job_.wait();
}

void CollisionOverlay::refresh(EditorController& c) { update(c, true); }

// Only what is drawn changed since the last build started, and lately: a gesture in flight, built once it pauses or
// commits.
bool CollisionOverlay::drawn_moving(const EditorController& c) const {
    if (!built_ || g_fault == OverlayFault::LaunchMidDrag) return false;
    Key now = key_of(c);
    now.surface = key_.surface;
    return now == key_ && std::chrono::steady_clock::now() - surface_changed_ < kDrawnSettle;
}

void CollisionOverlay::update(EditorController& c, bool hold_while_drawn_moves) {
    if (g_fault == OverlayFault::RebuildEveryRefresh) {
        wait(c);
        launch(c);
        return;
    }
    if (job_.valid() && job_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) take(c);
    if (job_.valid() || (built_ && key_of(c) == key_)) return;
    if (hold_while_drawn_moves && drawn_moving(c)) return;
    launch(c);
}

void CollisionOverlay::wait(EditorController& c) {
    if (job_.valid()) take(c);
}

void CollisionOverlay::take(EditorController& c) {
    std::shared_ptr<Built> built;
    try {
        built = job_.get();
    } catch (const std::exception& e) {
        failed_ = key_;   // the one job running was started for key_
        error_ = std::string("The collision view could not be built: ") + e.what();
        return;
    }
    adopt(c, std::move(built));
}

void CollisionOverlay::launch(EditorController& c) {
    job_done_ = {};
    mcp::ScopedEditFollow edit_follow;
    built_ = true;
    key_ = key_of(c);
    ++builds_;
    // The collision as read and what the export ships follow the document alone: a launch for a drawn-only change (a
    // paused drag) copies nothing of it. Otherwise the job reads both from one copy of the Document, written over the
    // last launch's so the release frame allocates only what grew.
    Key truth_key = key_;
    truth_key.surface = 0;
    truth_key.grab = false;   // a tint change re-reads nothing
    const bool same_document = shipped_key_ == truth_key;
    std::shared_ptr<const CollisionRead> read = same_document && g_fault != OverlayFault::LaunchMidDrag ? read_ : nullptr;
    std::shared_ptr<const Shipped> shipped = same_document ? shipped_ : nullptr;
    std::optional<EditorController::ShippedCollisionInput> input;
    if (read == nullptr || shipped == nullptr) {
        if (g_fault == OverlayFault::CopyOnLaunch) snapshot_ = {};
        input = c.shipped_collision_input(snapshot_);
        if (!input && snapshot_.document != nullptr) free_later(Replaced{{}, {}, {std::exchange(snapshot_, {}).document}});
    }
    std::shared_future<std::shared_ptr<const ShippedCollision>> shipped_result;
    if (shipped == nullptr) shipped_result = shared_shipped_collision(c, [&] { return input; });
    if (read == nullptr && (!input || !EditorController::collision_bodies_in(*input->document))) {
        auto empty = std::make_shared<Built>();
        empty->key = key_;
        empty->surface = surface_;
        adopt(c, std::move(empty));
        return;
    }
    std::shared_ptr<const EditorController::CollisionDecode> decode = read != nullptr ? read->decode : c.cached_collision_decode();
    // A slab's share on drawn surfaces follows only the stock slabs and the surface: an edit that moved nothing drawn
    // reuses it whole, and one that did measures again only the slabs near the triangles that left or joined.
    const bool same_slabs = decode != nullptr && decode == cover_decode_;
    std::shared_ptr<const std::vector<f32>> cover = same_slabs && surface_ == cover_surface_ ? cover_ : nullptr;
    std::shared_ptr<const std::vector<f32>> cover_before = same_slabs && cover == nullptr && surface_ != nullptr && cover_surface_ != nullptr ? cover_ : nullptr;
    std::shared_ptr<const Drawn>            surface_before = cover_before != nullptr ? cover_surface_ : nullptr;
    std::vector<CoverEntry> ring = cover == nullptr && surface_ != nullptr ? cover_ring_ : std::vector<CoverEntry>();
    const bool              ring_by_count = perf::mutant("of6-cover-ring-by-count");
    auto done = std::make_shared<std::promise<void>>();
    std::shared_future<void> job_done = done->get_future().share();
    job_ = ui::app_async([key = key_, read = std::move(read), decode = std::move(decode), cover = std::move(cover),
                                           cover_before = std::move(cover_before), surface_before = std::move(surface_before),
                                           surface = surface_, shipped = std::move(shipped), shipped_result = std::move(shipped_result),
                                           input = std::move(input), fault = g_fault, done, ring = std::move(ring), ring_by_count]() mutable {
        const SignalOnExit signal{*done};
        if (fault == OverlayFault::SlowJob) std::this_thread::sleep_for(std::chrono::milliseconds(500));
        if (fault == OverlayFault::BuildThrows) throw std::runtime_error("out of memory (injected)");
        auto built = std::make_shared<Built>();
        built->key = key;
        if (read == nullptr) {
            const std::optional<EditorController::CollisionBodyRefs> bodies = EditorController::collision_bodies_in(*input->document);
            read = std::make_shared<const CollisionRead>(read_collision(*bodies->bvh, *bodies->physics, std::move(decode)));
        }
        // A surface measured in the last few builds (an undo, a redo, an undo again) takes that build's cover whole.
        std::shared_ptr<const CoverSignature> signature;
        if (cover == nullptr && surface != nullptr) {
            signature = signature_of(*surface);
            if (signature != nullptr) cover = ring_cover(ring, read->decode.get(), *signature, ring_by_count);
        }
        if (cover == nullptr) {
            const std::vector<codecs::Triangle> drawn = surface != nullptr ? surface->flat() : std::vector<codecs::Triangle>();
            if (cover_before != nullptr)
                cover = std::make_shared<const std::vector<f32>>(codecs::update_render_cover(
                    read->decode->slabs, drawn, changed_triangles(*surface_before, *surface, drawn), codecs::kOwnTolerance, *cover_before));
            else
                cover = std::make_shared<const std::vector<f32>>(surface != nullptr ? codecs::render_cover(read->decode->slabs, drawn, codecs::kOwnTolerance)
                                                                                    : std::vector<f32>(read->decode->slabs.size(), 0.f));
        }
        if (shipped == nullptr) {
            auto fresh = std::make_shared<Shipped>();
            fresh->collision = shipped_result.get();
            fresh->exported = fresh->collision->modelled && fresh->collision->refusals.empty();
            if (fresh->exported) {
                fresh->keys.reserve(fresh->collision->solver.size() * 2);
                for (const codecs::Triangle& t : fresh->collision->solver) fresh->keys.insert(triangle_key(t));
            }
            fresh->basis = fresh->exported ? std::string() : stock_basis(*fresh->collision);
            shipped = std::move(fresh);
        }
        input.reset();   // the overlay's snapshot_ alone again, for the next launch to write over
        build(*read->decode, read->records, *cover, shipped->exported ? &shipped->collision->solver : nullptr, &shipped->keys,
              shipped->exported ? &shipped->collision->filters : nullptr, key.grab, *built);
        built->cover = std::move(cover);
        built->signature = std::move(signature);
        built->surface = std::move(surface);
        built->basis = shipped->basis;
        built->shipped = std::move(shipped);
        built->decode = read->decode;
        built->read = std::move(read);
        return built;
    });
    job_done_ = std::move(job_done);
}

void CollisionOverlay::adopt(EditorController& c, std::shared_ptr<Built> built) {
    // Held until the helper frees them: the last view's items and shipped key set are tens of thousands of allocations.
    Replaced replaced{{}, {}, {cover_, cover_decode_, cover_surface_, shipped_, read_, c.cached_collision_decode(), built}};
    c.adopt_collision_decode(built->key.source, built->decode);
    failed_.reset();
    error_.clear();
    // A build without collision (a level that has none) lets go of the previous level's decode, surface, cover and
    // shipped collision.
    cover_ = built->cover;
    cover_decode_ = built->cover != nullptr ? built->decode : nullptr;
    cover_surface_ = built->cover != nullptr ? built->surface : nullptr;
    const auto retire = [&](CoverEntry& e) {
        replaced.held.push_back(std::move(e.decode));
        replaced.held.push_back(std::move(e.signature));
        replaced.held.push_back(std::move(e.cover));
    };
    if (built->key.generation != cover_ring_generation_) {
        for (CoverEntry& e : cover_ring_) retire(e);
        cover_ring_.clear();
        cover_ring_generation_ = built->key.generation;
    }
    if (built->signature != nullptr && built->cover != nullptr) {
        for (auto it = cover_ring_.begin(); it != cover_ring_.end();) {
            if (it->cover != built->cover) {
                ++it;
                continue;
            }
            retire(*it);
            it = cover_ring_.erase(it);
        }
        cover_ring_.push_back({built->decode, built->signature, built->cover});
        if (cover_ring_.size() > kCoverRing) {
            retire(cover_ring_.front());
            cover_ring_.erase(cover_ring_.begin());
        }
    }
    shipped_ = built->shipped;
    read_ = built->read;
    shipped_key_ = built->key;
    shipped_key_.surface = 0;
    if (built->key.generation == c.document_generation()) {   // else another document's collision
        landed_ = built->key;
        replaced.items = std::move(items_);
        replaced.withheld = std::move(withheld_);
        replaced.held.push_back(std::move(view_));
        replaced.held.push_back(std::move(landed_listing_));
        items_ = std::make_shared<const std::vector<OverlayItem>>(std::move(built->items));
        landed_listing_ = std::make_shared<const CollisionLanded>(CollisionLanded{items_, built->decode});
        withheld_ = std::move(built->withheld);
        view_ = std::move(built->view);
        counts_ = built->counts;
        grab_counts_ = built->grab;
        basis_ = std::move(built->basis);
        ++view_revision_;
        std::erase_if(tickets_, [&](const auto& ticket) {
            if (ticket.first != built->key) return false;
            ticket.second->set_value();
            return true;
        });
    }
    free_later(std::move(replaced));
}

void CollisionOverlay::free_later(Replaced&& replaced) {
    if (g_fault == OverlayFault::FreeInline) {
        Replaced dying = std::move(replaced);
        return;
    }
    std::erase_if(freeing_, [](std::future<void>& f) { return f.wait_for(std::chrono::seconds(0)) == std::future_status::ready; });
    try {
        // Moved into the body so they die on the helper, not with the task state the UI thread releases.
        freeing_.push_back(ui::app_async([replaced = std::move(replaced)]() mutable { Replaced dying = std::move(replaced); }));
    } catch (const std::system_error&) {   // no thread to be had: the unwound capture freed them here
    }
}

const OverlayItem* CollisionOverlay::item(u64 key) const {
    const std::span<const OverlayItem> all = items();
    const auto it = std::lower_bound(all.begin(), all.end(), key, [](const OverlayItem& item, u64 k) { return item.key < k; });
    return it != all.end() && it->key == key ? &*it : nullptr;
}

std::optional<u64> CollisionOverlay::pick(const inspect::Ray& ray) const {
    std::optional<u64> nearest;
    f32                best = 0.f;
    for (const OverlayItem& item : items()) {
        for (const codecs::Triangle& t : item.triangles) {
            const std::optional<f32> along = ray_triangle(ray, t);
            if (along && (!nearest || *along < best)) {
                nearest = item.key;
                best = *along;
            }
        }
    }
    return nearest;
}

Obb SlabHandles::shown(const OverlayItem& item) const { return drag_ && drag_->key == item.key ? drag_->staged : item.box; }

void SlabHandles::run(EditorController& c, const OverlayItem* item, const SlabHandleInput& in) {
    if (drag_ && (item == nullptr || item->key != drag_->key || c.document_generation() != drag_->generation ||
                  c.collision_revision() != drag_->collision_revision || in.escape)) drag_.reset();
    hover_ = {};
    if (item == nullptr) return;
    if (drag_) {
        if (in.has_ray) drag_->staged = to_obb(inspect::drag_box(drag_->start, Trs{}, drag_->grab, drag_->press, in.ray, in.grid, in.angle_deg));
        if (!in.down) {
            const Obb box = drag_->staged;
            drag_.reset();
            if (g_fault != OverlayFault::NoCommit && !same_box(box, item->box)) status_ = c.set_smoothing_box(item->key, box);
        }
        return;
    }
    if (!in.has_ray) return;
    const f32 radius = slab_handle_radius(item->box, in.ray.origin, in.metres_per_pixel);
    const Obb grab = inspect::box_handle_extent(item->box, radius);
    hover_ = inspect::hit_box(in.ray, grab, radius, inspect::box_ring_radius(grab));
    if (in.pressed && hovered()) {
        drag_ = Drag{item->key, c.document_generation(), c.collision_revision(), {item->box.pos, item->box.rot, item->box.half}, hover_, in.ray, item->box};
    }
}

f32 slab_handle_radius(const Obb& box, const Vec3& eye, f32 metres_per_pixel) {
    return std::max(0.01f, length(sub(box.pos, eye)) * metres_per_pixel * kHandlePixels);
}

std::array<Vec3, 8> obb_corners(const Obb& box) {
    std::array<Vec3, 8> corners;
    for (int i = 0; i < 8; ++i) {
        const Vec3 local{(i & 1) ? box.half.x : -box.half.x, (i & 2) ? box.half.y : -box.half.y, (i & 4) ? box.half.z : -box.half.z};
        corners[i] = add(box.pos, inspect::rotate(box.rot, local));
    }
    return corners;
}

void slab_handle_shapes(const Obb& box, f32 radius, std::vector<OverlayLine>& lines, std::vector<Vec3>& dots) {
    const std::array<Vec3, 8> corners = obb_corners(box);
    for (int i = 0; i < 8; ++i) {
        for (const int bit : {1, 2, 4}) {
            if ((i & bit) == 0) lines.push_back({corners[i], corners[i | bit], OverlayTint::Selected});
        }
    }
    const Obb grab = inspect::box_handle_extent(box, radius);
    const f32 ring = inspect::box_ring_radius(grab);
    constexpr OverlayTint kAxisTint[3] = {OverlayTint::AxisX, OverlayTint::AxisY, OverlayTint::AxisZ};
    dots.push_back(box.pos);
    for (int axis = 0; axis < 3; ++axis) {
        const Vec3 along = axis_of(grab, axis);
        dots.push_back(add(grab.pos, scale(along, half_of(grab, axis))));
        dots.push_back(add(grab.pos, scale(along, -half_of(grab, axis))));
        const Vec3 u = axis_of(grab, (axis + 1) % 3), v = axis_of(grab, (axis + 2) % 3);
        Vec3 previous = add(grab.pos, scale(u, ring));
        for (int step = 1; step <= kRingSegments; ++step) {
            const f32  angle = 6.28318531f * static_cast<f32>(step) / kRingSegments;
            const Vec3 next = add(grab.pos, add(scale(u, ring * std::cos(angle)), scale(v, ring * std::sin(angle))));
            lines.push_back({previous, next, kAxisTint[axis]});
            previous = next;
        }
    }
}

Result<u64> place_smoothing_shape(EditorController& c, codecs::SmoothingKind kind, const Vec3& eye, const Vec3& forward, f32 distance) {
    const Vec3 ahead = g_fault == OverlayFault::PlaceBehind ? scale(forward, -1.f) : forward;
    Obb box;
    box.pos = add(eye, scale(ahead, distance));
    if (kind == codecs::SmoothingKind::Panel) {
        box.half = {1.f, 1.f, codecs::kPanelHalfThickness};
        box.rot = facing(scale(forward, -1.f));
    } else {
        box.half = {0.5f, 0.5f, 0.5f};
        box.rot = {0.f, 0.f, 0.f, 1.f};
    }
    const codecs::BodyFilter block_all = codecs::collision_preset_spec(static_cast<u32>(codecs::CollisionPreset::BlockAll))->filter;
    Result<u64> placed = c.add_smoothing_shape(kind, box, block_all);
    if (placed.has_value()) c.select_scene_object(SceneObjectRef{SceneObjectRef::Type::CollisionBody, 0, placed.value()});
    return placed;
}

std::vector<InvisibleShape> invisible_shapes(const EditorController& c) {
    std::vector<InvisibleShape> out;
    std::size_t                 blocks = 0, walls = 0;
    for (const codecs::SmoothingCollision& record : c.smoothing_collision()) {
        if (record.kind == codecs::SmoothingKind::Slab || record.deleted) continue;
        const bool        wall = record.kind == codecs::SmoothingKind::Panel;
        const std::size_t number = wall ? ++walls : ++blocks;
        out.push_back({record.key, wall, record.box, (wall ? "Invisible wall" : "Invisible block") + (number > 1 ? " " + std::to_string(number) : std::string())});
    }
    return out;
}

}  // namespace echo::ui

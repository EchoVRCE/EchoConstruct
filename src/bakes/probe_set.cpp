#include <echo/bakes/probe_set.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <numeric>
#include <optional>
#include <span>
#include <unordered_map>

#include <echo/codecs/probe_choice.hpp>
#include <echo/foundation/primitives.hpp>

#include "level_bvh.hpp"

namespace echo::bakes {
namespace {

using namespace level_geometry;

Vec3 rotate(const Quat& q, Vec3 v) {
    const Vec3 u{q.x, q.y, q.z};
    const Vec3 t = cross(u, v) * 2.f;
    return v + t * q.w + cross(u, t);
}
Vec3 unrotate(const Quat& q, Vec3 v) { return rotate(Quat{-q.x, -q.y, -q.z, q.w}, v); }

// m is row-major world <- local.
Quat quat_from_matrix(const f32 m[9]) {
    const f32 trace = m[0] + m[4] + m[8];
    Quat q;
    if (trace > 0.f) {
        const f32 s = std::sqrt(trace + 1.f) * 2.f;
        q = {(m[7] - m[5]) / s, (m[2] - m[6]) / s, (m[3] - m[1]) / s, 0.25f * s};
    } else if (m[0] > m[4] && m[0] > m[8]) {
        const f32 s = std::sqrt(1.f + m[0] - m[4] - m[8]) * 2.f;
        q = {0.25f * s, (m[1] + m[3]) / s, (m[2] + m[6]) / s, (m[7] - m[5]) / s};
    } else if (m[4] > m[8]) {
        const f32 s = std::sqrt(1.f + m[4] - m[0] - m[8]) * 2.f;
        q = {(m[1] + m[3]) / s, 0.25f * s, (m[5] + m[7]) / s, (m[2] - m[6]) / s};
    } else {
        const f32 s = std::sqrt(1.f + m[8] - m[0] - m[4]) * 2.f;
        q = {(m[2] + m[6]) / s, (m[5] + m[7]) / s, 0.25f * s, (m[3] - m[1]) / s};
    }
    return q;
}

bool inside(const Obb& box, Vec3 p) {
    const Vec3 local = unrotate(box.rot, p - box.pos);
    return std::fabs(local.x) <= box.half.x && std::fabs(local.y) <= box.half.y && std::fabs(local.z) <= box.half.z;
}


const std::array<Vec3, 14>& fit_directions() {
    static const std::array<Vec3, 14> dirs = [] {
        std::array<Vec3, 14> d{};
        const f32 k = 1.f / std::sqrt(3.f);
        d[0] = {1, 0, 0}, d[1] = {-1, 0, 0}, d[2] = {0, 1, 0}, d[3] = {0, -1, 0}, d[4] = {0, 0, 1}, d[5] = {0, 0, -1};
        u32 i = 6;
        for (const f32 x : {-k, k})
            for (const f32 y : {-k, k})
                for (const f32 z : {-k, k}) d[i++] = {x, y, z};
        return d;
    }();
    return dirs;
}

// 64 directions on a Fibonacci sphere: a probe's back-face share is measured on these.
const std::array<Vec3, 64>& coverage_directions() {
    static const std::array<Vec3, 64> dirs = [] {
        std::array<Vec3, 64> d{};
        const f32 golden = 3.14159265f * (3.f - std::sqrt(5.f));
        for (u32 i = 0; i < d.size(); ++i) {
            const f32 y = 1.f - 2.f * (static_cast<f32>(i) + 0.5f) / static_cast<f32>(d.size());
            const f32 r = std::sqrt(std::max(0.f, 1.f - y * y));
            d[i] = {std::cos(golden * static_cast<f32>(i)) * r, y, std::sin(golden * static_cast<f32>(i)) * r};
        }
        return d;
    }();
    return dirs;
}

f32 distance_outside(const Aabb& box, Vec3 p) {
    const Vec3 d = vmax(vmax(box.lo - p, p - box.hi), Vec3{});
    return length(d);
}

Vec3 centre_of(const Aabb& box) { return (box.lo + box.hi) * 0.5f; }

// The static's eight corners in the PVS volume's frame; their local bounds overlapping the volume counts
// as inside. That over-counts near a rotated volume, which keeps a warning, never hides one.
bool overlaps(const Obb& volume, const Aabb& box) {
    Vec3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
    for (int c = 0; c < 8; ++c) {
        const Vec3 corner{(c & 1) ? box.hi.x : box.lo.x, (c & 2) ? box.hi.y : box.lo.y, (c & 4) ? box.hi.z : box.lo.z};
        const Vec3 local = unrotate(volume.rot, corner - volume.pos);
        lo = vmin(lo, local);
        hi = vmax(hi, local);
    }
    const Vec3 h = volume.half;
    return lo.x <= h.x && hi.x >= -h.x && lo.y <= h.y && hi.y >= -h.y && lo.z <= h.z && hi.z >= -h.z;
}

bool outside_playable(const Aabb& box, std::span<const Obb> playable) {
    return !playable.empty() && std::none_of(playable.begin(), playable.end(), [&](const Obb& v) { return overlaps(v, box); });
}

Diagnostic cancelled() { return {Severity::Blocking, "BAKE.CANCELLED", "Cancelled.", {}, {}}; }

bool stopped(ProbeProgress* progress, f32 fraction) {
    if (progress == nullptr) return false;
    progress->fraction.store(fraction, std::memory_order_relaxed);
    return progress->cancel.load(std::memory_order_relaxed);
}

// Row-major world <- local; the inverse of quat_from_matrix.
void matrix_from_quat(const Quat& q, f32 m[9]) {
    m[0] = 1.f - 2.f * (q.y * q.y + q.z * q.z);
    m[1] = 2.f * (q.x * q.y - q.z * q.w);
    m[2] = 2.f * (q.x * q.z + q.y * q.w);
    m[3] = 2.f * (q.x * q.y + q.z * q.w);
    m[4] = 1.f - 2.f * (q.x * q.x + q.z * q.z);
    m[5] = 2.f * (q.y * q.z - q.x * q.w);
    m[6] = 2.f * (q.x * q.z - q.y * q.w);
    m[7] = 2.f * (q.y * q.z + q.x * q.w);
    m[8] = 1.f - 2.f * (q.x * q.x + q.y * q.y);
}

bool finite(Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

Diagnostic table_refusal(std::string code, std::string message) {
    return {Severity::Blocking, std::move(code), std::move(message), "author_probe_tables", {}};
}

bool open_at(const Layout& layout, Vec3 c, const FitParams& params) {
    if (layout.bvh.any_within(c, params.clearance)) return false;
    for (const Vec3& d : fit_directions()) {
        const Hit hit = layout.bvh.closest(c, d, params.reach);
        if (hit.any && hit.back) return false;
    }
    return true;
}

// A lattice over one PVS volume in its own frame, so a tube narrower than the level grid still gets
// candidates down its middle. Points outside the static bounds would be flagged outside the layout.
void seed_volume(const Obb& volume, f32 spacing, const Layout& layout, const FitParams& params, std::vector<Vec3>& open) {
    const auto count_along = [spacing](f32 half) { return std::max<u32>(1, static_cast<u32>(std::ceil(2.f * half / spacing))); };
    const u32 nx = count_along(volume.half.x), ny = count_along(volume.half.y), nz = count_along(volume.half.z);
    constexpr double kMaxSeeds = 100'000;
    if (static_cast<double>(nx) * ny * nz > kMaxSeeds) return;   // a volume that large is covered by the level grid
    for (u32 z = 0; z < nz; ++z)
        for (u32 y = 0; y < ny; ++y)
            for (u32 x = 0; x < nx; ++x) {
                const Vec3 local{volume.half.x * (2.f * (x + 0.5f) / nx - 1.f), volume.half.y * (2.f * (y + 0.5f) / ny - 1.f),
                                 volume.half.z * (2.f * (z + 0.5f) / nz - 1.f)};
                const Vec3 c = volume.pos + rotate(volume.rot, local);
                if (distance_outside(layout.bounds, c) > 0.f) continue;
                if (open_at(layout, c, params)) open.push_back(c);
            }
}

// A static probe_coverage judges: its bounds, and the point its probe is selected by.
struct Judged {
    Aabb bounds;
    Vec3 select_point;
};

std::vector<Judged> judged_statics(const BakeInputs& in, const Layout& layout) {
    std::vector<Judged> out;
    for (std::size_t i = 0; i < in.instances.size(); ++i) {
        const Aabb& box = layout.instance_bounds[i];
        if (box.lo.x > box.hi.x || in.instances[i].constant_probe) continue;
        const bool level_static = (in.instances[i].flags & kNewInstance) == 0;
        if (level_static && outside_playable(box, in.playable)) continue;
        const Affine3x4& w = in.instances[i].world;
        out.push_back({box, {w.m[0][3], w.m[1][3], w.m[2][3]}});
    }
    return out;
}

// For each candidate, the judged statics it lies within kFarFromProbeMetres of. Candidates are swept
// in x order so a static only tests those inside its x band.
std::vector<std::vector<u32>> reach_of(std::span<const Vec3> open, std::span<const Judged> judged) {
    std::vector<std::vector<u32>> reach(open.size());
    std::vector<u32> by_x(open.size());
    std::iota(by_x.begin(), by_x.end(), 0u);
    std::sort(by_x.begin(), by_x.end(), [&](u32 a, u32 b) { return open[a].x < open[b].x || (open[a].x == open[b].x && a < b); });
    for (u32 t = 0; t < judged.size(); ++t) {
        const Aabb& box = judged[t].bounds;
        const auto first = std::lower_bound(by_x.begin(), by_x.end(), box.lo.x - kFarFromProbeMetres,
                                            [&](u32 c, f32 x) { return open[c].x < x; });
        for (auto it = first; it != by_x.end() && open[*it].x <= box.hi.x + kFarFromProbeMetres; ++it) {
            if (distance_outside(box, open[*it]) <= kFarFromProbeMetres) reach[*it].push_back(t);
        }
    }
    return reach;
}

// What probe_coverage will see as probes are added: each judged static takes codecs::select_probe,
// the probe nearest its placement point (an equal distance keeps the earlier row), and is covered when that probe
// lies within kFarFromProbeMetres of its bounds.
class CoverageState {
public:
    explicit CoverageState(std::span<const Judged> judged)
        : judged_(judged), best_d2_(judged.size(), std::numeric_limits<f32>::max()), covered_(judged.size(), 0) {}

    bool covered(u32 t) const { return covered_[t] != 0; }

    // Statics newly covered minus statics a nearer, too-far probe would take from a covering one.
    int gain(Vec3 p) const {
        int net = 0;
        for (u32 t = 0; t < judged_.size(); ++t) {
            const Vec3 d = judged_[t].select_point - p;
            if (dot(d, d) >= best_d2_[t]) continue;
            net += (distance_outside(judged_[t].bounds, p) <= kFarFromProbeMetres ? 1 : 0) - covered_[t];
        }
        return net;
    }

    bool uncovers_any(Vec3 p) const {
        for (u32 t = 0; t < judged_.size(); ++t) {
            const Vec3 d = judged_[t].select_point - p;
            if (covered_[t] && dot(d, d) < best_d2_[t] && distance_outside(judged_[t].bounds, p) > kFarFromProbeMetres) return true;
        }
        return false;
    }

    void add(Vec3 p) {
        for (u32 t = 0; t < judged_.size(); ++t) {
            const Vec3 d = judged_[t].select_point - p;
            if (dot(d, d) >= best_d2_[t]) continue;
            best_d2_[t] = dot(d, d);
            covered_[t] = distance_outside(judged_[t].bounds, p) <= kFarFromProbeMetres ? 1 : 0;
        }
    }

private:
    std::span<const Judged> judged_;
    std::vector<f32> best_d2_;
    std::vector<int> covered_;
};

}  // namespace

bool same_bits(const ProbeSet& a, const ProbeSet& b) {
    return a.probes.size() == b.probes.size() && a.parallax.size() == b.parallax.size()
           && (a.probes.empty() || std::memcmp(a.probes.data(), b.probes.data(), a.probes.size() * sizeof(ProbeSpec)) == 0)
           && (a.parallax.empty() || std::memcmp(a.parallax.data(), b.parallax.data(), a.parallax.size() * sizeof(Obb)) == 0);
}

ProbeSet stock_probe_set(const codecs::ReflectionProbeResource& resource) {
    ProbeSet set;
    for (u32 i = 0; i < resource.boundingboxes.size(); ++i) {
        const codecs::ProbeBoundingBox& row = resource.boundingboxes[i];
        // rot is local <- world; the box's own rotation is its transpose, world <- local.
        const f32 world_from_local[9] = {row.rot[0], row.rot[3], row.rot[6], row.rot[1], row.rot[4],
                                         row.rot[7], row.rot[2], row.rot[5], row.rot[8]};
        Obb box;
        box.rot = quat_from_matrix(world_from_local);
        box.pos = row.probepos + rotate(box.rot, (row.min + row.max) * 0.5f);
        box.half = (row.max - row.min) * 0.5f;
        set.probes.push_back({i, row.probepos});
        set.parallax.push_back(box);
    }
    return set;
}

ResourceNameHash probe_set_resource_name() {
    static const auto name = static_cast<ResourceNameHash>(rad_hash_seeded(~0ull, "emk2.reflection_probe_set"));
    return name;
}

const model::ProbeSetBody* document_probe_set(const model::Document& doc) {
    for (const model::Resource& r : doc.resources) {
        if (r.kind != model::ResourceKind::ReflectionProbeSet || r.name != probe_set_resource_name()) continue;
        return std::get_if<model::ProbeSetBody>(&r.body);
    }
    return nullptr;
}

// Placement i: bounds = the parallax box, influence = a sphere at the capture position. Its radius
// stays 0 until RP0 says whether a fitted set carries influence volumes at all.
model::ProbeSetBody probe_set_body(const ProbeSet& set) {
    model::ProbeSetBody body;
    for (std::size_t i = 0; i < set.probes.size(); ++i) {
        model::ProbePlacement p;
        p.bounds = i < set.parallax.size() ? set.parallax[i] : Obb{};
        p.influence = {set.probes[i].position, 0.f};
        p.probe_index = set.probes[i].index;
        body.placements.push_back(p);
    }
    return body;
}

ProbeSet probe_set_from_body(const model::ProbeSetBody& body) {
    ProbeSet set;
    for (const model::ProbePlacement& p : body.placements) {
        set.probes.push_back({p.probe_index, p.influence.c});
        set.parallax.push_back(p.bounds);
    }
    return set;
}

ProbeSet probe_set_of(const BakeInputs& in) { return {in.probes, in.probe_parallax}; }

Result<ProbeSet> fit_probe_set(const BakeInputs& in, const FitParams& params, ProbeProgress* progress) {
    if (stopped(progress, 0.f)) return Result<ProbeSet>({cancelled()});
    const Layout layout = layout_of(in);
    ProbeSet set;
    if (stopped(progress, 0.2f)) return Result<ProbeSet>({cancelled()});
    if (!layout.any) return set;

    const Vec3 extent = layout.bounds.hi - layout.bounds.lo;
    // A backdrop kilometres out would make a 6 m grid of millions; the spacing widens to keep it bounded.
    constexpr double kMaxCandidates = 100'000;
    f32 spacing = params.spacing;
    const double cells = std::ceil(extent.x / spacing) * std::ceil(extent.y / spacing) * std::ceil(extent.z / spacing);
    if (cells > kMaxCandidates) spacing *= static_cast<f32>(std::cbrt(cells / kMaxCandidates)) * 1.01f;
    const auto count_along = [spacing](f32 e) { return std::max<u32>(1, static_cast<u32>(std::ceil(e / spacing))); };
    const u32 nx = count_along(extent.x), ny = count_along(extent.y), nz = count_along(extent.z);

    std::vector<Vec3> open;
    for (u32 z = 0; z < nz; ++z) {
        if (stopped(progress, 0.2f + 0.4f * static_cast<f32>(z) / static_cast<f32>(nz))) return Result<ProbeSet>({cancelled()});
        for (u32 y = 0; y < ny; ++y)
            for (u32 x = 0; x < nx; ++x) {
                const Vec3 c = layout.bounds.lo + Vec3{extent.x * ((x + 0.5f) / nx), extent.y * ((y + 0.5f) / ny),
                                                       extent.z * ((z + 0.5f) / nz)};
                if (open_at(layout, c, params)) open.push_back(c);
            }
    }
    for (std::size_t v = 0; v < in.playable.size(); ++v) {
        if (stopped(progress, 0.6f + 0.1f * static_cast<f32>(v) / static_cast<f32>(in.playable.size()))) {
            return Result<ProbeSet>({cancelled()});
        }
        seed_volume(in.playable[v], spacing, layout, params, open);
    }
    if (open.empty()) {
        return Result<ProbeSet>(std::vector<Diagnostic>{
            {Severity::Blocking, "BAKE.FIT.NO_OPEN_SPACE",
             "No open space was found for a reflection probe: every point of a " + std::to_string(spacing)
                 + " m grid over the level is within " + std::to_string(params.clearance)
                 + " m of a surface or sees the back of one.",
             {}, {}}});
    }

    const std::vector<Judged> judged = judged_statics(in, layout);
    const std::vector<std::vector<u32>> reach = reach_of(open, judged);
    if (stopped(progress, 0.75f)) return Result<ProbeSet>({cancelled()});
    CoverageState coverage(judged);
    std::vector<u8> taken(open.size(), 0);
    std::vector<f32> nearest(open.size(), std::numeric_limits<f32>::max());
    const Vec3 middle = centre_of(layout.bounds);
    Obb parallax;
    parallax.pos = middle;
    const f32 m = params.parallax_margin;
    parallax.half = extent * 0.5f + Vec3{m, m, m};
    const auto place = [&](std::size_t c) {
        set.probes.push_back({static_cast<u32>(set.probes.size()), open[c]});
        set.parallax.push_back(parallax);
        coverage.add(open[c]);
        taken[c] = 1;
        for (std::size_t i = 0; i < open.size(); ++i) {
            const Vec3 d = open[i] - open[c];
            nearest[i] = std::min(nearest[i], dot(d, d));
        }
    };
    const auto progress_at = [&](f32 from) {
        return from + 0.1f * static_cast<f32>(set.probes.size()) / static_cast<f32>(std::max<std::size_t>(1, params.max_probes));
    };

    // Coverage first: each probe is the candidate that covers the most judged statics still far, so a
    // narrow playable volume the spread would skip gets its probe before the cap is spent.
    std::vector<u32> bound(open.size()), order(open.size());
    while (set.probes.size() < params.max_probes) {
        if (stopped(progress, progress_at(0.8f))) return Result<ProbeSet>({cancelled()});
        for (std::size_t c = 0; c < open.size(); ++c) {
            bound[c] = 0;
            if (taken[c]) continue;
            for (const u32 t : reach[c]) bound[c] += coverage.covered(t) ? 0u : 1u;
        }
        std::iota(order.begin(), order.end(), 0u);
        std::stable_sort(order.begin(), order.end(), [&](u32 a, u32 b) { return bound[a] > bound[b]; });
        int best_gain = 0;
        std::size_t best = open.size();
        for (const u32 c : order) {
            if (static_cast<int>(bound[c]) <= best_gain) break;   // a candidate's gain never exceeds its bound
            const int gain = coverage.gain(open[c]);
            if (gain > best_gain) {
                best_gain = gain;
                best = c;
            }
        }
        if (best == open.size()) break;
        place(best);
    }

    // Then spread: farthest-point picks, skipping any that would take a static from its covering probe.
    if (set.probes.empty() && params.max_probes > 0) {
        std::size_t first = 0;
        for (std::size_t i = 1; i < open.size(); ++i) {
            const Vec3 a = open[i] - middle, b = open[first] - middle;
            if (dot(a, a) < dot(b, b)) first = i;
        }
        place(first);
    }
    const f32 min_sep2 = params.min_separation * params.min_separation;
    while (set.probes.size() < params.max_probes) {
        if (stopped(progress, progress_at(0.9f))) return Result<ProbeSet>({cancelled()});
        std::size_t next = open.size();
        f32 farthest = min_sep2;
        for (std::size_t i = 0; i < open.size(); ++i) {
            if (nearest[i] > farthest) {
                farthest = nearest[i];
                next = i;
            }
        }
        if (next == open.size()) break;
        if (coverage.uncovers_any(open[next])) {
            nearest[next] = 0.f;
            continue;
        }
        place(next);
    }
    if (stopped(progress, 1.f)) return Result<ProbeSet>({cancelled()});
    return set;
}

Result<std::vector<CoverageIssue>> probe_coverage(const ProbeSet& set, const BakeInputs& in, ProbeProgress* progress) {
    using R = Result<std::vector<CoverageIssue>>;
    std::vector<CoverageIssue> issues;
    if (stopped(progress, 0.f)) return R({cancelled()});
    if (in.instances.empty()) return issues;
    if (set.probes.empty()) {
        issues.push_back({kNoProbes, static_cast<u32>(in.instances.size()), 0.f});
        return issues;
    }
    const Layout layout = layout_of(in);
    for (std::size_t p = 0; p < set.probes.size(); ++p) {
        if (stopped(progress, 0.3f + 0.4f * static_cast<f32>(p) / static_cast<f32>(set.probes.size()))) return R({cancelled()});
        const ProbeSpec& probe = set.probes[p];
        const f32 outside = layout.any ? distance_outside(layout.bounds, probe.position) : 0.f;
        if (outside > 0.f) {
            issues.push_back({kProbeOutsideLayout, probe.index, outside});
            continue;
        }
        u32 back = 0;
        for (const Vec3& d : coverage_directions()) {
            const Hit hit = layout.bvh.closest(probe.position, d, FitParams{}.reach);
            back += hit.any && hit.back ? 1u : 0u;
        }
        const f32 share = static_cast<f32>(back) / static_cast<f32>(coverage_directions().size());
        if (share > kInsideSolidBackFraction) issues.push_back({kProbeInsideSolid, probe.index, share});
    }
    std::vector<codecs::ProbePoint> points;
    std::unordered_map<u32, std::size_t> slot_of;
    for (std::size_t i = 0; i < set.probes.size(); ++i) {
        points.push_back({set.probes[i].position, set.probes[i].index});
        slot_of.emplace(set.probes[i].index, i);
    }
    if (stopped(progress, 0.7f)) return R({cancelled()});
    for (u32 i = 0; i < in.instances.size(); ++i) {
        const Aabb& box = layout.instance_bounds[i];
        if (box.lo.x > box.hi.x || in.instances[i].constant_probe) continue;
        const bool level_static = (in.instances[i].flags & kNewInstance) == 0;
        if (in.probe_set_is_stock && level_static) continue;
        if (level_static && outside_playable(box, in.playable)) continue;
        const Affine3x4& w = in.instances[i].world;
        const u32 chosen = codecs::select_probe(points, Vec3{w.m[0][3], w.m[1][3], w.m[2][3]});
        const std::size_t slot = slot_of.at(chosen);
        // Measured to the object's bounds, not their centre: a floor or shell that surrounds its probe
        // is covered however far its centre lies (the centre rule flagged 150 unedited arena statics).
        const Vec3 centre = centre_of(box);
        const f32 metres = distance_outside(box, set.probes[slot].position);
        if (metres > kFarFromProbeMetres) {
            issues.push_back({kStaticFarFromProbe, i, metres});
        } else if (slot < set.parallax.size() && !inside(set.parallax[slot], centre)) {
            issues.push_back({kStaticOutsideParallax, i, metres});
        }
    }
    if (stopped(progress, 1.f)) return R({cancelled()});
    return issues;
}

Result<codecs::ReflectionProbeResource> author_probe_tables(const ProbeSet& set, const codecs::ReflectionProbeResource& base,
                                                            const ProbeTableOptions& options) {
    using R = Result<codecs::ReflectionProbeResource>;
    const std::size_t n = set.probes.size();
    if (n > codecs::kMaxReflectionProbes) {
        return R({table_refusal("BAKE.PROBE.TOO_MANY", "The level has " + std::to_string(n) + " reflection probes; the game reads at most "
                                                           + std::to_string(codecs::kMaxReflectionProbes)
                                                           + " (one byte picks the cube).")});
    }
    if (!options.force_authored && same_bits(set, stock_probe_set(base))) return base;
    if (set.parallax.size() != n) {
        return R({table_refusal("BAKE.PROBE.TABLE.PARALLAX", std::to_string(n) + " probes have " + std::to_string(set.parallax.size())
                                                                 + " parallax boxes; every bounding-box row needs its box.")});
    }
    codecs::ReflectionProbeResource out;
    bool stock_positions = n == base.boundingboxes.size();
    u32 renumbered = 0, mirrored = 0, normalised = 0, clamped = 0;
    constexpr f32 kF16Reach = 65000.f;   // under the f16 limit (65504), so a cut corner stays finite
    for (u32 i = 0; i < n; ++i) {
        const ProbeSpec& probe = set.probes[i];
        Obb box = set.parallax[i];
        const std::string which = "probe " + std::to_string(i);
        if (probe.index != i) {
            if (!options.heal) {
                return R({table_refusal("BAKE.PROBE.TABLE.ORDER", which + " is numbered " + std::to_string(probe.index)
                                                                      + "; row i must be probe i (points, offsets and static bytes index by row).")});
            }
            ++renumbered;   // the tables index by row; the number itself is written nowhere
        }
        Quat& q = box.rot;
        const bool finite_rot = std::isfinite(q.x) && std::isfinite(q.y) && std::isfinite(q.z) && std::isfinite(q.w);
        const bool negative = box.half.x < 0.f || box.half.y < 0.f || box.half.z < 0.f;
        if (!finite(probe.position) || !finite(box.pos) || !finite(box.half) || !finite_rot || (negative && !options.heal)) {
            return R({table_refusal("BAKE.PROBE.TABLE.VALUE", which + " has a position, box or rotation that is not a finite box.")});
        }
        if (negative) {
            box.half = {std::fabs(box.half.x), std::fabs(box.half.y), std::fabs(box.half.z)};
            ++mirrored;
        }
        const f32 norm = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
        if (std::fabs(norm * norm - 1.f) > 1e-3f) {
            if (!options.heal) {
                return R({table_refusal("BAKE.PROBE.TABLE.ROTATION", which + ": the parallax box rotation is not a unit quaternion.")});
            }
            q = norm > 1e-6f ? Quat{q.x / norm, q.y / norm, q.z / norm, q.w / norm} : Quat{0.f, 0.f, 0.f, 1.f};
            ++normalised;
        }
        codecs::ProbeBoundingBox row;
        f32 world_from_local[9];
        matrix_from_quat(q, world_from_local);
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c) row.rot[r * 3 + c] = world_from_local[c * 3 + r];
        row.probepos = probe.position;
        const Vec3 centre = unrotate(q, box.pos - probe.position);
        row.min = centre - box.half;
        row.max = centre + box.half;
        bool past_f16 = false;
        for (f32* v : {&row.min.x, &row.min.y, &row.min.z, &row.max.x, &row.max.y, &row.max.z}) {
            if (std::fabs(*v) < 65504.f) continue;
            if (!options.heal) {
                return R({table_refusal("BAKE.PROBE.TABLE.F16", which + ": the parallax box reaches " + std::to_string(*v)
                                                                    + " m from its capture point; the game stores it as a 16-bit float (< 65504).")});
            }
            *v = std::clamp(*v, -kF16Reach, kF16Reach);
            past_f16 = true;
        }
        clamped += past_f16 ? 1u : 0u;
        out.points.push_back({probe.position, i});
        out.boundingboxes.push_back(row);
        out.mipcounts.push_back(9);
        out.gpuoffsets.push_back(i * codecs::kProbeCubeBytes);
        stock_positions = stock_positions && std::memcmp(&probe.position, &base.boundingboxes[i].probepos, sizeof(Vec3)) == 0;
    }
    std::vector<Diagnostic> notes;
    const auto note = [&](const char* code, u32 count, const std::string& what) {
        if (count != 0) notes.push_back({Severity::Info, code, what + " (" + std::to_string(count) + (count == 1 ? " probe)." : " probes)."), {}, {}});
    };
    note("BAKE.PROBE.TABLE.ORDER", renumbered, "Reflection probes numbered out of order are numbered by their row");
    note("BAKE.PROBE.TABLE.VALUE", mirrored, "Parallax boxes of negative size are used at their positive size");
    note("BAKE.PROBE.TABLE.ROTATION", normalised, "Parallax box rotations that were not unit rotations are normalised");
    note("BAKE.PROBE.TABLE.F16", clamped, "Parallax boxes reaching past 65 km from their capture point, the farthest the game stores, are cut there");
    const bool spheres = options.keep_stock_boxes && stock_positions && n > 0 && !base.spheres.empty();
    if (spheres && !options.heal) {
        return R({table_refusal("BAKE.PROBE.TABLE.SPHERES", "The level's probes have influence spheres; no level ships one, so they "
                                                                "are not re-authored.")});
    }
    if (spheres) {
        notes.push_back({Severity::Info, "BAKE.PROBE.TABLE.SPHERES",
                         "The level's probes had influence spheres, which no game level ships; the probes are written without them.", {}, {}});
    } else if (options.keep_stock_boxes && stock_positions && n > 0) {
        for (const codecs::ProbeBox& b : base.boxes) {
            codecs::ProbeBox box;
            box.invrot = b.invrot;
            box.center = b.center;
            box.min = b.min;
            box.max = b.max;
            box.probeidx = b.probeidx;
            out.boxes.push_back(box);
        }
    }
    out.gpumemsize = static_cast<u32>(n) * codecs::kProbeCubeBytes;
    R result(std::move(out));
    for (Diagnostic& d : notes) result.add(std::move(d));
    return result;
}

u16 f16_truncated(f32 x) {
    const u32 bits = std::bit_cast<u32>(x);
    const u16 sign = static_cast<u16>((bits >> 16) & 0x8000u);
    const f32 a = std::fabs(x);
    if (a >= 65536.f) return static_cast<u16>(sign | 0x7C00u);
    if (a < 0x1p-15f) return sign;
    return static_cast<u16>(sign | ((((bits & 0x7FFFFFFFu) << 3) + 0x40000000u) >> 16));
}

ProbeGpuRecord probe_gpu_record(const codecs::ProbeBoundingBox& row) {
    Quat q = quat_from_matrix(row.rot);
    const f32 len = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (len > 0.f) q = {q.x / len, q.y / len, q.z / len, q.w / len};
    const auto snorm = [](f32 v) { return static_cast<u32>(static_cast<u16>(static_cast<int>(std::clamp(v, -1.f, 1.f) * 32767.f))); };
    const auto half = [](f32 v) { return static_cast<u32>(f16_truncated(v)); };
    return {snorm(q.x) | snorm(q.y) << 16,
            snorm(q.z) | snorm(q.w) << 16,
            std::bit_cast<u32>(row.probepos.x),
            std::bit_cast<u32>(row.probepos.y),
            std::bit_cast<u32>(row.probepos.z),
            half(row.min.x) | half(row.min.y) << 16,
            half(row.min.z) | half(row.max.x) << 16,
            half(row.max.y) | half(row.max.z) << 16};
}

std::vector<Diagnostic> coverage_warnings(std::span<const CoverageIssue> issues) {
    std::array<u32, 6> count{};
    u32 statics = 0;
    for (const CoverageIssue& issue : issues) {
        if (issue.kind < count.size()) ++count[issue.kind];
        if (issue.kind == kNoProbes) statics = issue.subject;
    }
    const std::string offer = " Lighting options > Place reflection points for me puts them where this layout needs them.";
    const auto plural = [](u32 n, const char* one, const char* many) { return std::to_string(n) + " " + (n == 1 ? one : many); };
    std::vector<Diagnostic> out;
    const auto warn = [&](const char* code, std::string text) {
        out.push_back({Severity::Warning, code, std::move(text) + offer, {}, {}});
    };
    if (count[kNoProbes]) {
        warn("BAKE.PROBES.NONE", "This level has no reflection probes, so its " + plural(statics, "object reflects", "objects reflect")
                                     + " nothing.");
    }
    if (count[kProbeInsideSolid]) {
        warn("BAKE.PROBES.SOLID", plural(count[kProbeInsideSolid], "reflection probe is", "reflection probes are")
                                      + " inside a wall: its reflections show the inside of the geometry.");
    }
    if (count[kProbeOutsideLayout]) {
        warn("BAKE.PROBES.OUTSIDE", plural(count[kProbeOutsideLayout], "reflection probe is", "reflection probes are")
                                        + " outside the level's layout.");
    }
    if (const u32 far = count[kStaticFarFromProbe] + count[kStaticOutsideParallax]) {
        warn("BAKE.PROBES.FAR", plural(far, "object is", "objects are") + " far from any reflection probe (more than "
                                    + std::to_string(static_cast<int>(kFarFromProbeMetres))
                                    + " m, or outside its probe's box): their reflections show another part of the level.");
    }
    return out;
}

}  // namespace echo::bakes

namespace echo::bakes {

namespace detail {
bool g_probe_not_finite_refuses = false;   // bake6_tests' probe-nan mutant
}  // namespace detail

namespace {

bool box_holds(const Obb& box, Vec3 p) {
    const Quat inverse{-box.rot.x, -box.rot.y, -box.rot.z, box.rot.w};
    const Vec3 local = rotate(inverse, p - box.pos);
    return std::abs(local.x) <= box.half.x && std::abs(local.y) <= box.half.y && std::abs(local.z) <= box.half.z;
}

// The probes and their parallax boxes, as one world box; empty (lo > hi) for a set with no probes.
Aabb probe_set_bounds(const ProbeSet& set) {
    Aabb bounds{Vec3{INFINITY, INFINITY, INFINITY}, Vec3{-INFINITY, -INFINITY, -INFINITY}};
    const auto grow = [&](Vec3 p) {
        bounds.lo = Vec3{std::min(bounds.lo.x, p.x), std::min(bounds.lo.y, p.y), std::min(bounds.lo.z, p.z)};
        bounds.hi = Vec3{std::max(bounds.hi.x, p.x), std::max(bounds.hi.y, p.y), std::max(bounds.hi.z, p.z)};
    };
    for (const ProbeSpec& probe : set.probes) grow(probe.position);
    for (const Obb& box : set.parallax) {
        for (int corner = 0; corner < 8; ++corner) {
            const Vec3 local{(corner & 1) ? box.half.x : -box.half.x, (corner & 2) ? box.half.y : -box.half.y,
                             (corner & 4) ? box.half.z : -box.half.z};
            const Vec3 offset = rotate(box.rot, local);
            grow(Vec3{box.pos.x + offset.x, box.pos.y + offset.y, box.pos.z + offset.z});
        }
    }
    return bounds;
}

// BAKE.PROBE.NOT_FINITE heals: each unusable coordinate takes the set's bounds centre; the point then moves to the
// centre of the probe volume that holds it, if one does, and is clamped inside the bounds.
Vec3 finite_probe_position(const ProbeSet& set, Vec3 position) {
    const Aabb bounds = probe_set_bounds(set);
    const bool empty = bounds.lo.x > bounds.hi.x;
    const Vec3 centre = empty ? Vec3{} : Vec3{(bounds.lo.x + bounds.hi.x) / 2, (bounds.lo.y + bounds.hi.y) / 2,
                                              (bounds.lo.z + bounds.hi.z) / 2};
    Vec3 p{std::isfinite(position.x) ? position.x : centre.x, std::isfinite(position.y) ? position.y : centre.y,
           std::isfinite(position.z) ? position.z : centre.z};
    for (const Obb& box : set.parallax) {
        if (box_holds(box, p)) {
            p = box.pos;
            break;
        }
    }
    if (empty) return p;
    return Vec3{std::clamp(p.x, bounds.lo.x, bounds.hi.x), std::clamp(p.y, bounds.lo.y, bounds.hi.y),
                std::clamp(p.z, bounds.lo.z, bounds.hi.z)};
}

}  // namespace

Result<ProbeSet> with_probe_at(ProbeSet set, Vec3 position) {
    std::optional<Diagnostic> healed;
    if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z)) {
        if (detail::g_probe_not_finite_refuses) {
            return Result<ProbeSet>(std::vector<Diagnostic>{
                {Severity::Blocking, "BAKE.PROBE.NOT_FINITE", "A reflection probe needs a finite position.", {}, {}}});
        }
        position = finite_probe_position(set, position);
        healed = Diagnostic{Severity::Warning, "BAKE.PROBE.NOT_FINITE",
                            "The new reflection probe had no usable position, so it was placed at (" + std::to_string(position.x)
                                + ", " + std::to_string(position.y) + ", " + std::to_string(position.z)
                                + "), inside the level's probes. Move it where you want it.",
                            {}, {}};
    }
    if (set.probes.size() >= codecs::kMaxReflectionProbes || set.parallax.size() != set.probes.size()) {
        return Result<ProbeSet>(std::vector<Diagnostic>{
            {Severity::Blocking, "BAKE.PROBE.TOO_MANY",
             "The level already has " + std::to_string(set.probes.size()) + " reflection probes, the most it can carry.", {}, {}}});
    }
    Obb box;
    box.pos = position;
    box.half = Vec3{kAddedProbeHalfExtent, kAddedProbeHalfExtent, kAddedProbeHalfExtent};
    f32 nearest = INFINITY;
    for (std::size_t i = 0; i < set.probes.size(); ++i) {
        const Vec3 d = set.probes[i].position - position;
        const f32  distance = d.x * d.x + d.y * d.y + d.z * d.z;
        if (distance < nearest && box_holds(set.parallax[i], position)) {
            nearest = distance;
            box = set.parallax[i];
        }
    }
    set.probes.push_back({static_cast<u32>(set.probes.size()), position});
    set.parallax.push_back(box);
    Result<ProbeSet> added(std::move(set));
    if (healed) added.add(std::move(*healed));
    return added;
}

}  // namespace echo::bakes

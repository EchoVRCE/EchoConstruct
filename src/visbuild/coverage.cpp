#include <echo/visbuild/coverage.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <tuple>

namespace echo::visbuild {
namespace {

CoverageFaults g_faults;

constexpr double kThin = 1.0e-6;        // a residual piece no thicker than this is a seam, not a hole (5.7)
constexpr double kPlaneEps = 1.0e-10;   // a vertex this close to a clip plane lies on it
constexpr std::size_t kOctreePieceCap = 256;
constexpr std::size_t kExactPieceCap = 1u << 16;

struct D3 {
    double x{}, y{}, z{};
};
D3 operator+(D3 a, D3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
D3 operator-(D3 a, D3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
D3 operator*(D3 a, double s) { return {a.x * s, a.y * s, a.z * s}; }
double dot(D3 a, D3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
D3 cross(D3 a, D3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
double at(D3 v, int a) { return a == 0 ? v.x : a == 1 ? v.y : v.z; }
D3 of(Vec3 v) { return {v.x, v.y, v.z}; }

struct Zone {
    D3 centre;
    std::array<D3, 3> axis;
    std::array<double, 3> half;
    D3 lo, hi;   // AABB
};

void set_bounds(Zone& z) {
    D3 reach;
    for (int k = 0; k < 3; ++k) {
        double r = 0;
        for (int i = 0; i < 3; ++i) r += std::fabs(at(z.axis[i], k)) * z.half[i];
        (k == 0 ? reach.x : k == 1 ? reach.y : reach.z) = r;
    }
    z.lo = z.centre - reach;
    z.hi = z.centre + reach;
}

// The octree's frame: world vectors of its axes and the rotation its emitted boxes carry.
struct Frame {
    std::array<D3, 3> axis{D3{1, 0, 0}, D3{0, 1, 0}, D3{0, 0, 1}};
    Quat rotation{};
};
D3 to_frame(const Frame& f, D3 v) { return {dot(f.axis[0], v), dot(f.axis[1], v), dot(f.axis[2], v)}; }
D3 to_world(const Frame& f, D3 v) { return f.axis[0] * v.x + f.axis[1] * v.y + f.axis[2] * v.z; }

Zone in_frame(const Zone& z, const Frame& f) {
    Zone out = z;
    out.centre = to_frame(f, z.centre);
    for (int i = 0; i < 3; ++i) out.axis[i] = to_frame(f, z.axis[i]);
    set_bounds(out);
    return out;
}

bool finite(Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

// The codecs' rotate() in double, on the normalised quaternion.
D3 rotate(double x, double y, double z, double w, D3 v) {
    const D3 u{x, y, z};
    const D3 t = cross(u, v) * 2.0;
    return v + t * w + cross(u, t);
}

std::optional<Zone> zone_of(const codecs::VisibilityBox& b) {
    const Quat q = b.rotation;
    if (!finite(b.centre) || !finite(b.half) || !std::isfinite(q.x) || !std::isfinite(q.y) || !std::isfinite(q.z)
        || !std::isfinite(q.w) || !(b.half.x > 0) || !(b.half.y > 0) || !(b.half.z > 0))
        return std::nullopt;
    const double n = std::sqrt(double(q.x) * q.x + double(q.y) * q.y + double(q.z) * q.z + double(q.w) * q.w);
    if (!(n > 0)) return std::nullopt;
    Zone z;
    z.centre = of(b.centre);
    z.half = {b.half.x, b.half.y, b.half.z};
    const std::array<D3, 3> unit{D3{1, 0, 0}, D3{0, 1, 0}, D3{0, 0, 1}};
    for (int i = 0; i < 3; ++i) z.axis[i] = rotate(q.x / n, q.y / n, q.z / n, q.w / n, unit[i]);
    set_bounds(z);
    return z;
}

// Separating-axis test of an AABB (centre c, half e) against a zone. True when they share volume: touching
// faces count as apart, which only ever emits a node as fill (safe). The edge-cross axes use a strict test with a
// guarded |R|, so a degenerate (parallel-edge) axis never separates.
bool meets(D3 c, D3 e, const Zone& z) {
    for (int k = 0; k < 3; ++k)
        if (at(z.lo, k) >= at(c, k) + at(e, k) || at(z.hi, k) <= at(c, k) - at(e, k)) return false;
    const D3 t = z.centre - c;
    double r[3][3], ar[3][3];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
            r[i][j] = at(z.axis[j], i);
            ar[i][j] = std::fabs(r[i][j]) + 1e-12;
        }
    for (int j = 0; j < 3; ++j) {
        const double ra = at(e, 0) * ar[0][j] + at(e, 1) * ar[1][j] + at(e, 2) * ar[2][j];
        if (std::fabs(dot(t, z.axis[j])) >= ra + z.half[j]) return false;
    }
    for (int i = 0; i < 3; ++i) {
        const int i1 = (i + 1) % 3, i2 = (i + 2) % 3;
        for (int j = 0; j < 3; ++j) {
            const int j1 = (j + 1) % 3, j2 = (j + 2) % 3;
            const double ra = at(e, i1) * ar[i2][j] + at(e, i2) * ar[i1][j];
            const double rb = z.half[j1] * ar[i][j2] + z.half[j2] * ar[i][j1];
            if (std::fabs(at(t, i2) * r[i1][j] - at(t, i1) * r[i2][j]) > ra + rb) return false;
        }
    }
    return true;
}

bool contains(const Zone& z, D3 p, double slack) {
    const D3 d = p - z.centre;
    for (int i = 0; i < 3; ++i)
        if (std::fabs(dot(d, z.axis[i])) > z.half[i] + slack) return false;
    return true;
}

// A convex piece as its faces, each a planar vertex loop with its outward normal.
struct Face {
    std::vector<D3> loop;
    D3 normal;
};
using Piece = std::vector<Face>;

Piece box_piece(D3 lo, D3 hi) {
    const auto corner = [&](int i) { return D3{i & 1 ? hi.x : lo.x, i & 2 ? hi.y : lo.y, i & 4 ? hi.z : lo.z}; };
    return {{{corner(0), corner(4), corner(6), corner(2)}, {-1, 0, 0}}, {{corner(1), corner(3), corner(7), corner(5)}, {1, 0, 0}},
            {{corner(0), corner(1), corner(5), corner(4)}, {0, -1, 0}}, {{corner(2), corner(6), corner(7), corner(3)}, {0, 1, 0}},
            {{corner(0), corner(2), corner(3), corner(1)}, {0, 0, -1}}, {{corner(4), corner(5), corner(7), corner(6)}, {0, 0, 1}}};
}

// The part of `p` with dot(n, x) <= d.
Piece clip(const Piece& p, D3 n, double d) {
    Piece out;
    std::vector<D3> on;
    for (const Face& f : p) {
        Face kept{{}, f.normal};
        for (std::size_t k = 0; k < f.loop.size(); ++k) {
            const D3 a = f.loop[k], b = f.loop[(k + 1) % f.loop.size()];
            const double da = dot(n, a) - d, db = dot(n, b) - d;
            if (da <= kPlaneEps) {
                kept.loop.push_back(a);
                if (da >= -kPlaneEps) on.push_back(a);
            }
            if ((da < -kPlaneEps && db > kPlaneEps) || (da > kPlaneEps && db < -kPlaneEps)) {
                const D3 x = a + (b - a) * (da / (da - db));
                kept.loop.push_back(x);
                on.push_back(x);
            }
        }
        if (kept.loop.size() >= 3) out.push_back(std::move(kept));
    }
    std::vector<D3> cap;
    for (const D3& v : on) {
        bool seen = false;
        for (const D3& c : cap) {
            const D3 g = v - c;
            if (dot(g, g) < 1e-20) {
                seen = true;
                break;
            }
        }
        if (!seen) cap.push_back(v);
    }
    if (cap.size() >= 3 && !out.empty()) {
        D3 g{};
        for (const D3& v : cap) g = g + v;
        g = g * (1.0 / static_cast<double>(cap.size()));
        const D3 seed = std::fabs(n.x) < 0.9 ? D3{1, 0, 0} : D3{0, 1, 0};
        const D3 u = cross(n, seed), w = cross(n, u);
        std::sort(cap.begin(), cap.end(), [&](D3 l, D3 r) {
            return std::atan2(dot(l - g, w), dot(l - g, u)) < std::atan2(dot(r - g, w), dot(r - g, u));
        });
        out.push_back({std::move(cap), n});
    }
    return out;
}

bool thin(const Piece& p) {
    if (p.size() < 4) return true;
    for (const Face& f : p) {
        double lo = std::numeric_limits<double>::max(), hi = -lo;
        for (const Face& g : p)
            for (const D3& v : g.loop) {
                const double s = dot(f.normal, v);
                lo = std::min(lo, s);
                hi = std::max(hi, s);
            }
        if (hi - lo <= kThin) return true;
    }
    return false;
}

double volume(const Piece& p) {
    double v = 0;
    for (const Face& f : p) {
        D3 area{};
        for (std::size_t k = 0; k < f.loop.size(); ++k) area = area + cross(f.loop[k], f.loop[(k + 1) % f.loop.size()]);
        v += std::fabs(dot(area, f.normal)) * 0.5 * dot(f.normal, f.loop[0]) / 3.0;
    }
    return std::max(v, 0.0);
}

struct Difference {
    bool inside{};
    bool capped{};     // the piece count hit the cap: undecided, treated as not inside
    double  residual{};   // volume of the box the zones leave uncovered
};

// box minus the union of `zones`, by clipping each piece against each zone's six planes.
Difference difference(D3 lo, D3 hi, const std::vector<const Zone*>& zones, std::size_t piece_cap) {
    std::vector<Piece> pieces{box_piece(lo, hi)}, next;
    for (const Zone* z : zones) {
        next.clear();
        for (const Piece& piece : pieces) {
            Piece rest = piece;
            for (int i = 0; i < 6 && !rest.empty(); ++i) {
                const D3 n = i < 3 ? z->axis[i] : z->axis[i - 3] * -1.0;
                const double d = dot(n, z->centre) + z->half[i % 3];
                Piece outside = clip(rest, n * -1.0, -d);
                if (!thin(outside)) next.push_back(std::move(outside));
                rest = clip(rest, n, d);
                if (thin(rest)) rest.clear();
            }
        }
        pieces.swap(next);
        if (pieces.empty()) return {true, false, 0.0};
        if (pieces.size() > piece_cap) return {false, true, 0.0};
    }
    Difference out;
    for (const Piece& p : pieces) out.residual += volume(p);
    return out;
}

std::array<D3, 9> probes(D3 lo, D3 hi) {
    std::array<D3, 9> p;
    for (int i = 0; i < 8; ++i) p[i] = {i & 1 ? hi.x : lo.x, i & 2 ? hi.y : lo.y, i & 4 ? hi.z : lo.z};
    p[8] = (lo + hi) * 0.5;
    return p;
}

bool covered(D3 p, const std::vector<const Zone*>& zones, double slack) {
    for (const Zone* z : zones)
        if (contains(*z, p, slack)) return true;
    return false;
}

bool one_zone_holds(D3 lo, D3 hi, const std::vector<const Zone*>& zones) {
    const std::array<D3, 9> p = probes(lo, hi);
    for (const Zone* z : zones) {
        bool all = true;
        for (int i = 0; i < 8 && all; ++i) all = contains(*z, p[i], kThin);
        if (all) return true;
    }
    return false;
}

bool corners_each_covered(D3 lo, D3 hi, const std::vector<const Zone*>& zones) {
    const std::array<D3, 9> p = probes(lo, hi);
    for (int i = 0; i < 8; ++i)
        if (!covered(p[i], zones, kThin)) return false;
    return true;
}

// A probe outside every zone by more than kThin cannot sit in a seam, so the box is not inside.
bool probe_escapes(D3 lo, D3 hi, const std::vector<const Zone*>& zones) {
    for (const D3& p : probes(lo, hi))
        if (!covered(p, zones, kThin)) return true;
    return false;
}

std::vector<const Zone*> meeting(D3 lo, D3 hi, const std::vector<const Zone*>& zones) {
    const D3 c = (lo + hi) * 0.5, e = (hi - lo) * 0.5;
    std::vector<const Zone*> out;
    for (const Zone* z : zones)
        if (meets(c, e, *z)) out.push_back(z);
    return out;
}

bool inside(D3 lo, D3 hi, const std::vector<const Zone*>& zones, std::size_t piece_cap) {
    if (zones.empty()) return false;
    if (g_faults.inside_by_corners) return corners_each_covered(lo, hi, zones);
    if (one_zone_holds(lo, hi, zones)) return true;
    if (probe_escapes(lo, hi, zones)) return false;
    return difference(lo, hi, zones, piece_cap).inside;
}

// Emitted boxes in double. Every coordinate comes from one formula (a grid corner or a zone face), so boxes that
// abut share bit-identical coordinates and merging can compare them exactly.
struct DBox {
    std::array<double, 3> lo, hi;
};

DBox dbox(D3 lo, D3 hi) { return {{lo.x, lo.y, lo.z}, {hi.x, hi.y, hi.z}}; }

// Off-axis components below this make a zone axis-aligned: its float box then differs from the AABB by at most
// half * 1e-6, far inside kFillPad.
constexpr double kAxisAlignedTolerance = 1.0e-6;
constexpr std::size_t kBoxPieceCap = 64;

bool axis_aligned(const Zone& z) {
    for (const D3& a : z.axis) {
        const double big = std::max({std::fabs(a.x), std::fabs(a.y), std::fabs(a.z)});
        if (std::fabs(a.x) + std::fabs(a.y) + std::fabs(a.z) - big > kAxisAlignedTolerance) return false;
    }
    return true;
}

// An axis-aligned zone as an exact AABB: the centre plus each half extent on the world axis its local axis maps to.
DBox aligned_box(const Zone& z) {
    DBox b{};
    for (int i = 0; i < 3; ++i) {
        const D3 a = z.axis[i];
        const int k = std::fabs(a.x) >= std::fabs(a.y) && std::fabs(a.x) >= std::fabs(a.z) ? 0 : std::fabs(a.y) >= std::fabs(a.z) ? 1 : 2;
        b.lo[k] = at(z.centre, k) - z.half[i];
        b.hi[k] = at(z.centre, k) + z.half[i];
    }
    return b;
}

bool thin_box(const DBox& b) {
    for (int k = 0; k < 3; ++k)
        if (b.hi[k] - b.lo[k] <= kThin) return true;
    return false;
}

double box_volume(const DBox& b) { return (b.hi[0] - b.lo[0]) * (b.hi[1] - b.lo[1]) * (b.hi[2] - b.lo[2]); }

// a minus z as at most six boxes: the slabs below and above z on x, then on y within z's x range, then on z.
void subtract_box(const DBox& a, const DBox& z, std::vector<DBox>& out) {
    for (int k = 0; k < 3; ++k)
        if (z.lo[k] >= a.hi[k] || z.hi[k] <= a.lo[k]) {
            out.push_back(a);
            return;
        }
    DBox rest = a;
    for (int k = 0; k < 3; ++k) {
        if (z.lo[k] > rest.lo[k]) {
            DBox below = rest;
            below.hi[k] = z.lo[k];
            if (!thin_box(below)) out.push_back(below);
            rest.lo[k] = z.lo[k];
        }
        if (z.hi[k] < rest.hi[k]) {
            DBox above = rest;
            above.lo[k] = z.hi[k];
            if (!thin_box(above)) out.push_back(above);
            rest.hi[k] = z.hi[k];
        }
    }
}

// The node minus the union of axis-aligned zones, exactly; nullopt past the piece cap.
std::optional<std::vector<DBox>> aligned_difference(const DBox& node, const std::vector<const Zone*>& zones) {
    std::vector<DBox> pieces{node}, next;
    for (const Zone* z : zones) {
        const DBox zb = aligned_box(*z);
        next.clear();
        for (const DBox& p : pieces) subtract_box(p, zb, next);
        pieces.swap(next);
        if (pieces.size() > kBoxPieceCap) return std::nullopt;
    }
    return pieces;
}

void merge_along(std::vector<DBox>& boxes, int a) {
    const int b = (a + 1) % 3, c = (a + 2) % 3;
    const auto key = [&](const DBox& x) { return std::tie(x.lo[b], x.hi[b], x.lo[c], x.hi[c], x.lo[a]); };
    std::sort(boxes.begin(), boxes.end(), [&](const DBox& l, const DBox& r) { return key(l) < key(r); });
    std::vector<DBox> out;
    out.reserve(boxes.size());
    for (const DBox& x : boxes) {
        if (!out.empty()) {
            DBox& y = out.back();
            if (y.lo[b] == x.lo[b] && y.hi[b] == x.hi[b] && y.lo[c] == x.lo[c] && y.hi[c] == x.hi[c] && y.hi[a] == x.lo[a]) {
                y.hi[a] = x.hi[a];
                continue;
            }
        }
        out.push_back(x);
    }
    boxes.swap(out);
}

struct Octree {
    D3 origin;
    double unit{};
    std::vector<DBox> emitted;
    double overlapped{}, union_volume{};

    D3 corner(i64 x, i64 y, i64 z) const {
        return {origin.x + static_cast<double>(x) * unit, origin.y + static_cast<double>(y) * unit, origin.z + static_cast<double>(z) * unit};
    }

    void visit(i64 x, i64 y, i64 z, i64 size, const std::vector<const Zone*>& parent) {
        const D3 lo = corner(x, y, z), hi = corner(x + size, y + size, z + size);
        const std::vector<const Zone*> zones = meeting(lo, hi, parent);
        const DBox box = dbox(lo, hi);
        if (zones.empty()) {
            emitted.push_back(box);
            return;
        }
        const double vol = (hi.x - lo.x) * (hi.y - lo.y) * (hi.z - lo.z);
        // Axis-aligned zones subtract exactly as boxes: the node's uncovered part is emitted as it is, with no
        // split to fill_min and no zone volume lost to fill.
        if (!g_faults.inside_by_corners && std::all_of(zones.begin(), zones.end(), [](const Zone* z) { return axis_aligned(*z); })) {
            if (std::optional<std::vector<DBox>> rest = aligned_difference(box, zones)) {
                double uncovered = 0;
                for (const DBox& b : *rest) uncovered += box_volume(b);
                union_volume += std::max(0.0, vol - uncovered);
                emitted.insert(emitted.end(), rest->begin(), rest->end());
                return;
            }
        }
        if (size == 1) {
            if (inside(lo, hi, zones, kOctreePieceCap)) {
                union_volume += vol;
                return;
            }
            // A capped difference leaves the overlap unknown; it is counted as none (the share is a lower bound).
            const Difference d = difference(lo, hi, zones, kOctreePieceCap);
            const double covered_volume = d.capped ? 0.0 : std::max(0.0, vol - d.residual);
            overlapped += covered_volume;
            union_volume += covered_volume;
            emitted.push_back(box);
            return;
        }
        if (inside(lo, hi, zones, kOctreePieceCap)) {
            union_volume += vol;
            return;
        }
        const i64 h = size / 2;
        for (int k = 0; k < 8; ++k) visit(x + (k & 1 ? h : 0), y + (k & 2 ? h : 0), z + (k & 4 ? h : 0), h, zones);
    }
};

codecs::VisibilityBox box_of(const Frame& f, D3 lo, D3 hi, double pad) {
    const D3 c = to_world(f, (lo + hi) * 0.5), h = (hi - lo) * 0.5;
    return {{static_cast<f32>(c.x), static_cast<f32>(c.y), static_cast<f32>(c.z)},
            f.rotation,
            {static_cast<f32>(h.x + pad), static_cast<f32>(h.y + pad), static_cast<f32>(h.z + pad)}};
}

Diagnostic refusal(std::string code, Severity severity, std::string message) {
    return {severity, std::move(code), std::move(message), "visibility", std::nullopt};
}

}  // namespace

void set_coverage_faults(const CoverageFaults& faults) { g_faults = faults; }

bool box_inside_union(const Aabb& box, std::span<const codecs::VisibilityBox> zones) {
    std::vector<Zone> owned;
    owned.reserve(zones.size());
    for (const codecs::VisibilityBox& b : zones)
        if (std::optional<Zone> z = zone_of(b)) owned.push_back(*z);
    std::vector<const Zone*> all;
    for (const Zone& z : owned) all.push_back(&z);
    const D3 lo = of(box.lo), hi = of(box.hi);
    return inside(lo, hi, meeting(lo, hi, all), kExactPieceCap);
}

Result<Coverage> build_coverage(std::span<const codecs::VisibilityBox> zones, Aabb reachable, const CoverageSettings& s) {
    if (!(s.fill_min > 0) || !std::isfinite(s.fill_min) || s.max_fill == 0 || !(s.margin >= 0) || !(s.slab_overlap > 0))
        return std::vector<Diagnostic>{refusal("VIS.ALL_VISIBLE", Severity::Blocking, "coverage settings are invalid")};
    std::vector<Zone> owned;
    owned.reserve(zones.size());
    for (std::size_t i = 0; i < zones.size(); ++i) {
        std::optional<Zone> z = zone_of(zones[i]);
        if (!z)
            return std::vector<Diagnostic>{refusal("VIS.ALL_VISIBLE", Severity::Blocking,
                                                   "zone " + std::to_string(i) + " has a non-finite or empty box")};
        owned.push_back(*z);
    }
    D3 lo{std::numeric_limits<double>::max(), std::numeric_limits<double>::max(), std::numeric_limits<double>::max()};
    D3 hi = lo * -1.0;
    const auto grow = [&](D3 a, D3 b) {
        lo = {std::min(lo.x, a.x), std::min(lo.y, a.y), std::min(lo.z, a.z)};
        hi = {std::max(hi.x, b.x), std::max(hi.y, b.y), std::max(hi.z, b.z)};
    };
    std::vector<std::size_t> canonical(owned.size());
    for (std::size_t i = 0; i < canonical.size(); ++i) canonical[i] = i;
    std::sort(canonical.begin(), canonical.end(), [&](std::size_t l, std::size_t r) {
        return std::memcmp(&zones[l], &zones[r], sizeof(codecs::VisibilityBox)) < 0;
    });
    // The octree runs in the frame that makes the most zones axis-aligned: those subtract exactly as boxes, and only
    // nodes meeting the others split down to fill_min.
    const auto aligned_count = [&](const Frame& f) {
        return static_cast<std::size_t>(std::count_if(owned.begin(), owned.end(), [&](const Zone& z) { return axis_aligned(in_frame(z, f)); }));
    };
    Frame frame;
    std::size_t best = aligned_count(frame);
    for (const std::size_t i : canonical) {
        const Frame f{owned[i].axis, zones[i].rotation};
        if (const std::size_t n = aligned_count(f); n > best) {
            best = n;
            frame = f;
        }
    }
    for (Zone& z : owned) z = in_frame(z, frame);
    for (const Zone& z : owned) grow(z.lo, z.hi);
    if (finite(reachable.lo) && finite(reachable.hi) && reachable.lo.x <= reachable.hi.x && reachable.lo.y <= reachable.hi.y
        && reachable.lo.z <= reachable.hi.z)
        for (int k = 0; k < 8; ++k) {
            const D3 p = to_frame(frame, {k & 1 ? reachable.hi.x : reachable.lo.x, k & 2 ? reachable.hi.y : reachable.lo.y,
                                          k & 4 ? reachable.hi.z : reachable.lo.z});
            grow(p, p);
        }
    if (lo.x > hi.x) lo = hi = D3{};
    const D3 margin{s.margin, s.margin, s.margin};
    lo = lo - margin;
    hi = hi + margin;
    const D3 mid = (lo + hi) * 0.5;
    const double extent = std::max({hi.x - lo.x, hi.y - lo.y, hi.z - lo.z});

    std::vector<const Zone*> all;
    for (const Zone& z : owned) all.push_back(&z);
    // The box difference partitions by zone order; a canonical order keeps the output identical on shuffled input.
    std::sort(all.begin(), all.end(), [&](const Zone* l, const Zone* r) {
        const codecs::VisibilityBox& a = zones[static_cast<std::size_t>(l - owned.data())];
        const codecs::VisibilityBox& b = zones[static_cast<std::size_t>(r - owned.data())];
        return std::memcmp(&a, &b, sizeof a) < 0;
    });

    for (u32 attempt = 0; attempt <= s.max_coarsen; ++attempt) {
        const double unit = static_cast<double>(s.fill_min) * std::ldexp(1.0, static_cast<int>(attempt));
        i64 cells = 1;
        while (static_cast<double>(cells) * unit < extent) cells *= 2;
        const double side = static_cast<double>(cells) * unit;
        Octree tree;
        tree.origin = mid - D3{side, side, side} * 0.5;
        tree.unit = unit;
        tree.visit(0, 0, 0, cells, all);
        if (g_faults.no_fill) tree.emitted.clear();
        for (int a = 0; a < 3; ++a) merge_along(tree.emitted, a);
        if (tree.emitted.size() > s.max_fill) continue;

        Coverage out;
        out.fill_min_used = static_cast<f32>(unit);
        out.zone_volume_overlapped = tree.overlapped;
        out.zone_union_volume = tree.union_volume;
        out.fill.reserve(tree.emitted.size());
        for (const DBox& b : tree.emitted) out.fill.push_back(box_of(frame, {b.lo[0], b.lo[1], b.lo[2]}, {b.hi[0], b.hi[1], b.hi[2]}, kFillPad));
        const D3 clo = tree.origin, chi = tree.origin + D3{side, side, side};
        out.cube = box_of(frame, clo, chi, 0.0);
        const double o = s.slab_overlap;
        const double far = std::max({static_cast<double>(s.far) * std::sqrt(3.0), std::fabs(clo.x), std::fabs(clo.y), std::fabs(clo.z), std::fabs(chi.x),
                                  std::fabs(chi.y), std::fabs(chi.z)}) + 2 * o;
        out.slabs = {box_of(frame, {chi.x - o, -far, -far}, {far, far, far}, 0.0),
                     box_of(frame, {-far, -far, -far}, {clo.x + o, far, far}, 0.0),
                     box_of(frame, {clo.x - o, chi.y - o, -far}, {chi.x + o, far, far}, 0.0),
                     box_of(frame, {clo.x - o, -far, -far}, {chi.x + o, clo.y + o, far}, 0.0),
                     box_of(frame, {clo.x - o, clo.y - o, chi.z - o}, {chi.x + o, chi.y + o, far}, 0.0),
                     box_of(frame, {clo.x - o, clo.y - o, -far}, {chi.x + o, chi.y + o, clo.z + o}, 0.0)};
        return out;
    }
    return std::vector<Diagnostic>{refusal(
        "VIS.BUDGET", Severity::Warning,
        "coverage needs more than " + std::to_string(s.max_fill) + " fill boxes even at fill_min "
            + std::to_string(s.fill_min * static_cast<f32>(1u << s.max_coarsen)) + " m; the level ships all-visible")};
}

}  // namespace echo::visbuild

#include <echo/visbuild/sight_lines.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <numeric>
#include <thread>

#include <echo/visbuild/coverage.hpp>

namespace echo::visbuild {
namespace {

constexpr double kOnPlane = 1.0e-3;       // a wall this flat, and two walls this close, share a plane
constexpr double kSeam = 1.0e-3;          // walls grow by this, so abutting pieces leave no seam
constexpr double kZoneShrink = 5.0e-3;    // zones overlap their neighbours by the fill pad; that is not a view
constexpr double kSlack = 2.0e-3;         // float error along a followed line
constexpr double kThickestWall = 1.0;     // behind a wall face, no thicker than this, is the inside of the wall
constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr std::size_t kMaxPieces = 48;
constexpr std::size_t kMaxOpenings = 12;
constexpr std::size_t kBeams = 4;         // kept apart per cell face; past that the nearest two merge

double at(OraclePoint p, int a) { return a == 0 ? p.x : a == 1 ? p.y : p.z; }

using Point2 = std::array<double, 2>;
using Polygon = std::vector<Point2>;
struct Rect {
    double lo[2]{}, hi[2]{};
};
struct Bounds {
    std::array<double, 3> lo{kInf, kInf, kInf}, hi{-kInf, -kInf, -kInf};
};

// The part of a convex polygon with n . p <= d.
Polygon clip(const Polygon& in, double nu, double nv, double d) {
    Polygon out;
    for (std::size_t i = 0; i < in.size(); ++i) {
        const Point2 a = in[i], b = in[(i + 1) % in.size()];
        const double da = nu * a[0] + nv * a[1] - d, db = nu * b[0] + nv * b[1] - d;
        if (da <= 0) out.push_back(a);
        if ((da < 0 && db > 0) || (da > 0 && db < 0)) {
            const double t = da / (da - db);
            out.push_back({a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t});
        }
    }
    return out;
}

double area_of(const Polygon& p) {
    double twice = 0;
    for (std::size_t i = 0; i < p.size(); ++i) {
        const Point2 a = p[i], b = p[(i + 1) % p.size()];
        twice += a[0] * b[1] - a[1] * b[0];
    }
    return std::fabs(twice) / 2;
}

// A wall triangle grown by the seam. The half planes include its own bounds, or a sharp corner would reach far out.
struct Cover {
    struct Half {
        double nu, nv, d;
    };
    std::array<Half, 7> halves;
    Rect                bounds;
};

Cover cover_of(const WallTriangle& t) {
    Cover c;
    for (int k = 0; k < 2; ++k) {
        c.bounds.lo[k] = std::min({t.p[0][k], t.p[1][k], t.p[2][k]}) - kSeam;
        c.bounds.hi[k] = std::max({t.p[0][k], t.p[1][k], t.p[2][k]}) + kSeam;
    }
    const double turn = (t.p[1][0] - t.p[0][0]) * (t.p[2][1] - t.p[0][1]) - (t.p[1][1] - t.p[0][1]) * (t.p[2][0] - t.p[0][0]);
    const double side = turn > 0 ? 1.0 : -1.0;
    for (int i = 0; i < 3; ++i) {
        const Point2 a = t.p[i], b = t.p[(i + 1) % 3];
        const double du = b[0] - a[0], dv = b[1] - a[1], len = std::hypot(du, dv);
        const double nu = side * dv / len, nv = -side * du / len;
        c.halves[i] = {nu, nv, nu * a[0] + nv * a[1] + kSeam};
    }
    c.halves[3] = {1, 0, c.bounds.hi[0]};
    c.halves[4] = {-1, 0, -c.bounds.lo[0]};
    c.halves[5] = {0, 1, c.bounds.hi[1]};
    c.halves[6] = {0, -1, -c.bounds.lo[1]};
    return c;
}

bool overlap(const Rect& a, const Rect& b) {
    return a.lo[0] < b.hi[0] && b.lo[0] < a.hi[0] && a.lo[1] < b.hi[1] && b.lo[1] < a.hi[1];
}

bool holds(const Cover& c, const Rect& r) {
    for (const Cover::Half& h : c.halves) {
        const double far = std::max(h.nu * r.lo[0], h.nu * r.hi[0]) + std::max(h.nv * r.lo[1], h.nv * r.hi[1]);
        if (far > h.d) return false;
    }
    return true;
}

// True when the covers together leave nothing of the rectangle uncovered.
bool covered(const Rect& r, const std::vector<const Cover*>& covers) {
    std::vector<Polygon> pieces{{{r.lo[0], r.lo[1]}, {r.hi[0], r.lo[1]}, {r.hi[0], r.hi[1]}, {r.lo[0], r.hi[1]}}};
    std::vector<Polygon> next;
    for (const Cover* c : covers) {
        next.clear();
        for (Polygon& piece : pieces) {
            Polygon rest = std::move(piece);
            for (const Cover::Half& h : c->halves) {
                Polygon outside = clip(rest, -h.nu, -h.nv, -h.d);
                if (outside.size() >= 3 && area_of(outside) > 1.0e-8) next.push_back(std::move(outside));
                rest = clip(rest, h.nu, h.nv, h.d);
                if (rest.size() < 3) break;
            }
        }
        pieces.swap(next);
        if (pieces.empty()) return true;
        if (pieces.size() > kMaxPieces) return false;
    }
    return false;
}

// What sight passes through on one cell face, for one direction of travel.
struct Face {
    bool              bare{true};   // no wall lies on it
    std::vector<Rect> open;         // empty and not bare: closed
};

std::vector<Rect> openings(const Rect& face, const std::vector<const Cover*>& covers, double grid) {
    if (covers.size() <= 8 && covered(face, covers)) return {};
    std::size_t n[2];
    double step[2];
    for (int k = 0; k < 2; ++k) {
        const double side = face.hi[k] - face.lo[k];
        n[k] = static_cast<std::size_t>(std::clamp(std::ceil(side / grid), 1.0, 96.0));
        step[k] = side / static_cast<double>(n[k]);
    }
    const auto patch = [&](std::size_t u, std::size_t v) {
        return Rect{{face.lo[0] + static_cast<double>(u) * step[0], face.lo[1] + static_cast<double>(v) * step[1]},
                    {face.lo[0] + static_cast<double>(u + 1) * step[0], face.lo[1] + static_cast<double>(v + 1) * step[1]}};
    };
    std::vector<u8> open(n[0] * n[1], 1);
    std::vector<std::vector<const Cover*>> on(open.size());
    for (const Cover* c : covers) {
        std::size_t first[2], last[2];
        for (int k = 0; k < 2; ++k) {
            const double top = static_cast<double>(n[k] - 1);
            first[k] = static_cast<std::size_t>(std::clamp(std::floor((c->bounds.lo[k] - face.lo[k]) / step[k]), 0.0, top));
            last[k] = static_cast<std::size_t>(std::clamp(std::floor((c->bounds.hi[k] - face.lo[k]) / step[k]), 0.0, top));
        }
        for (std::size_t v = first[1]; v <= last[1]; ++v)
            for (std::size_t u = first[0]; u <= last[0]; ++u) {
                const std::size_t i = v * n[0] + u;
                if (!open[i]) continue;
                if (holds(*c, patch(u, v))) open[i] = 0;
                else on[i].push_back(c);
            }
    }
    for (std::size_t i = 0; i < open.size(); ++i)
        if (open[i] && !on[i].empty() && covered(patch(i % n[0], i / n[0]), on[i])) open[i] = 0;

    std::vector<Rect> out;
    for (std::size_t i = 0; i < open.size(); ++i) {
        if (!open[i]) continue;
        const std::size_t u0 = i % n[0], v0 = i / n[0];
        std::size_t u1 = u0, v1 = v0;
        while (u1 + 1 < n[0] && open[v0 * n[0] + u1 + 1]) ++u1;
        const auto row_open = [&](std::size_t v) {
            for (std::size_t u = u0; u <= u1; ++u)
                if (!open[v * n[0] + u]) return false;
            return true;
        };
        while (v1 + 1 < n[1] && row_open(v1 + 1)) ++v1;
        for (std::size_t v = v0; v <= v1; ++v)
            for (std::size_t u = u0; u <= u1; ++u) open[v * n[0] + u] = 0;
        const Rect lo = patch(u0, v0), hi = patch(u1, v1);
        Rect grown;
        for (int k = 0; k < 2; ++k) {
            grown.lo[k] = std::max(face.lo[k], lo.lo[k] - grid);
            grown.hi[k] = std::min(face.hi[k], hi.hi[k] + grid);
        }
        out.push_back(grown);
    }
    if (out.size() > kMaxOpenings) {
        Rect hull = out.front();
        for (const Rect& r : out)
            for (int k = 0; k < 2; ++k) {
                hull.lo[k] = std::min(hull.lo[k], r.lo[k]);
                hull.hi[k] = std::max(hull.hi[k], r.hi[k]);
            }
        out.assign(1, hull);
    }
    return out;
}

template <class Work>
void parallel(std::size_t count, u32 threads, Work&& work) {
    if (threads == 0) threads = std::clamp(std::thread::hardware_concurrency(), 2u, 9u) - 1;
    threads = static_cast<u32>(std::min<std::size_t>(threads, count));
    std::atomic<std::size_t> next{0};
    const auto run = [&] {
        for (std::size_t i = next++; i < count; i = next++) work(i);
    };
    std::vector<std::jthread> pool;
    for (u32 t = 1; t < threads; ++t) pool.emplace_back(run);
    run();
}

struct Grid {
    std::array<std::vector<double>, 3> edge;    // cell k of an axis spans edge[k]..edge[k + 1]
    std::array<std::size_t, 3>         n{};
    std::array<std::vector<Face>, 3>   face[2]; // [towards -axis][axis][plane * cells of the plane + v * nu + u]
    std::vector<u8>                    solid;

    std::size_t cell(const std::array<std::size_t, 3>& c) const { return (c[2] * n[1] + c[1]) * n[0] + c[0]; }
    std::size_t face_index(int axis, std::size_t plane, std::size_t u, std::size_t v) const {
        const std::size_t nu = n[(axis + 1) % 3], nv = n[(axis + 2) % 3];
        return (plane * nv + v) * nu + u;
    }
};

Bounds bounds_of(const codecs::VisibilityBox& b) {
    const Quat& q = b.rotation;
    const double len = std::sqrt(double(q.x) * q.x + double(q.y) * q.y + double(q.z) * q.z + double(q.w) * q.w);
    const double x = q.x / len, y = q.y / len, z = q.z / len, w = q.w / len;
    const double m[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                            {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                            {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};
    const double c[3] = {b.centre.x, b.centre.y, b.centre.z}, h[3] = {b.half.x, b.half.y, b.half.z};
    Bounds out;
    for (int a = 0; a < 3; ++a) {
        double reach = std::fabs(m[a][0]) * h[0] + std::fabs(m[a][1]) * h[1] + std::fabs(m[a][2]) * h[2];
        reach = std::max(reach - kZoneShrink, reach / 2);
        out.lo[a] = c[a] - reach;
        out.hi[a] = c[a] + reach;
    }
    return out;
}

// The cells an interval touches on one axis.
std::pair<std::size_t, std::size_t> span_of(const std::vector<double>& edge, double lo, double hi) {
    const std::size_t last = edge.size() - 2;
    const auto index = [&](double x) {
        const auto it = std::upper_bound(edge.begin(), edge.end(), x);
        return std::min<std::size_t>(it == edge.begin() ? 0 : static_cast<std::size_t>(it - edge.begin()) - 1, last);
    };
    return {index(lo), index(hi)};
}

// Cells that hold nothing but the inside of a wall: no surface crosses them, the first wall met in every direction
// closes them off, and across the wall's thickness both sides are seen from behind. (Its ends may lie flush against
// another wall's face.) Nobody looks out of a wall and nothing in one can be seen.
void find_solid(Grid& g, std::span<const OracleTriangle> triangles) {
    const std::size_t cells = g.n[0] * g.n[1] * g.n[2];
    std::vector<u8> crossed(cells, 0);
    for (const OracleTriangle& t : triangles) {
        if (!t.occludes) continue;
        std::pair<std::size_t, std::size_t> s[3];
        bool flat = false;   // or outside the area altogether
        for (int a = 0; a < 3; ++a) {
            const double lo = std::min({at(t.a, a), at(t.b, a), at(t.c, a)}), hi = std::max({at(t.a, a), at(t.b, a), at(t.c, a)});
            flat |= hi < g.edge[a].front() || lo > g.edge[a].back();
            if (hi - lo <= kOnPlane)
                flat |= std::ranges::any_of(g.edge[a], [&](double e) { return std::fabs(e - (lo + hi) / 2) <= 2 * kOnPlane; });
            s[a] = span_of(g.edge[a], lo + kOnPlane, std::max(lo, hi - kOnPlane));
        }
        if (flat) continue;
        for (std::size_t z = s[2].first; z <= s[2].second; ++z)
            for (std::size_t y = s[1].first; y <= s[1].second; ++y)
                for (std::size_t x = s[0].first; x <= s[0].second; ++x) crossed[g.cell({x, y, z})] = 1;
    }
    g.solid.assign(cells, 0);
    for (std::size_t z = 0; z < g.n[2]; ++z)
        for (std::size_t y = 0; y < g.n[1]; ++y)
            for (std::size_t x = 0; x < g.n[0]; ++x) {
                const std::array<std::size_t, 3> start{x, y, z};
                bool thin = false;
                bool inside = !crossed[g.cell(start)];
                for (int a = 0; a < 3 && inside; ++a) {
                    double reached[2]{};
                    bool   from_behind = true;
                    for (int back = 0; back < 2 && inside; ++back) {
                        std::array<std::size_t, 3> c = start;
                        for (;;) {
                            if (back ? c[a] == 0 : c[a] + 1 == g.n[a]) {
                                inside = false;
                                break;
                            }
                            const std::size_t i = g.face_index(a, back ? c[a] - 1 : c[a], c[(a + 1) % 3], c[(a + 2) % 3]);
                            const Face &out = g.face[back][a][i], &in = g.face[!back][a][i];
                            if (!in.bare) {
                                inside = in.open.empty();
                                from_behind &= out.bare;
                                reached[back] = g.edge[a][back ? c[a] : c[a] + 1];
                                break;
                            }
                            if (!out.bare) inside = false;
                            c[a] = back ? c[a] - 1 : c[a] + 1;
                            if (crossed[g.cell(c)]) inside = false;
                            if (!inside) break;
                        }
                    }
                    thin |= from_behind && reached[0] - reached[1] <= kThickestWall;
                }
                g.solid[g.cell(start)] = inside && thin;
            }
}

Grid build_grid(const Bounds& area, std::span<const OracleTriangle> triangles, const std::vector<WallPlane>& planes, const SightOptions& opt) {
    Grid g;
    std::array<std::vector<const WallPlane*>, 3> kept;
    std::array<std::size_t, 3> n{1, 1, 1};
    for (const WallPlane& p : planes) {
        const int a = p.axis;
        if (p.at <= area.lo[a] + kOnPlane || p.at >= area.hi[a] - kOnPlane || n[a] > opt.max_planes) continue;
        if ((n[a] + 1) * n[(a + 1) % 3] * n[(a + 2) % 3] > opt.max_cells) continue;
        ++n[a];
        kept[a].push_back(&p);
    }
    g.n = n;
    for (int a = 0; a < 3; ++a) {
        std::ranges::sort(kept[a], {}, &WallPlane::at);
        g.edge[a].push_back(area.lo[a]);
        for (const WallPlane* p : kept[a]) g.edge[a].push_back(p->at);
        g.edge[a].push_back(area.hi[a]);
        for (auto& side : g.face) side[a].resize((n[a] - 1) * n[(a + 1) % 3] * n[(a + 2) % 3]);
    }
    std::vector<std::pair<int, std::size_t>> jobs;
    for (int a = 0; a < 3; ++a)
        for (std::size_t k = 0; k < kept[a].size(); ++k) jobs.emplace_back(a, k);
    parallel(jobs.size(), opt.threads, [&](std::size_t j) {
        const auto [a, k] = jobs[j];
        const std::vector<double>&eu = g.edge[(a + 1) % 3], &ev = g.edge[(a + 2) % 3];
        const std::size_t nu = eu.size() - 1, nv = ev.size() - 1;
        std::vector<Cover> covers;
        covers.reserve(kept[a][k]->walls.size());
        for (const WallTriangle& w : kept[a][k]->walls) covers.push_back(cover_of(w));
        for (int back = 0; back < 2; ++back) {
            std::vector<std::vector<const Cover*>> on(nu * nv);
            for (std::size_t w = 0; w < covers.size(); ++w) {
                if (!kept[a][k]->walls[w].blocks[back]) continue;
                const Rect& b = covers[w].bounds;
                const auto su = span_of(eu, b.lo[0], b.hi[0]), sv = span_of(ev, b.lo[1], b.hi[1]);
                for (std::size_t v = sv.first; v <= sv.second; ++v)
                    for (std::size_t u = su.first; u <= su.second; ++u) {
                        // A grown edge barely over the line is the neighbour's wall, not this face's.
                        const Rect face{{eu[u] + 2 * kSeam, ev[v] + 2 * kSeam}, {eu[u + 1] - 2 * kSeam, ev[v + 1] - 2 * kSeam}};
                        if (overlap(face, b)) on[v * nu + u].push_back(&covers[w]);
                    }
            }
            for (std::size_t i = 0; i < on.size(); ++i) {
                if (on[i].empty()) continue;
                const std::size_t u = i % nu, v = i / nu;
                Face& f = g.face[back][a][g.face_index(a, k, u, v)];
                f.bare = false;
                f.open = openings({{eu[u], ev[v]}, {eu[u + 1], ev[v + 1]}}, on[i], opt.grid);
            }
        }
    });
    find_solid(g, triangles);
    return g;
}

constexpr int kPairs[3][2] = {{0, 1}, {0, 2}, {1, 2}};

// Bounds on the lines that reach a cell, all of them running towards + on every (mirrored) axis: where they enter,
// and per axis pair (a, b) how far they move along b for each metre along a.
struct Beam {
    std::array<double, 3> lo, hi;
    std::array<double, 3> steep_lo, steep_hi;

    double least(int a, int b) const {
        if (a < b) return steep_lo[a + b - 1];
        const double r = steep_hi[a + b - 1];
        return r == kInf ? 0 : 1 / r;
    }
    double most(int a, int b) const {
        if (a < b) return steep_hi[a + b - 1];
        const double r = steep_lo[a + b - 1];
        return r == 0 ? kInf : 1 / r;
    }
    void widen(const Beam& o) {
        for (int k = 0; k < 3; ++k) {
            lo[k] = std::min(lo[k], o.lo[k]);
            hi[k] = std::max(hi[k], o.hi[k]);
            steep_lo[k] = std::min(steep_lo[k], o.steep_lo[k]);
            steep_hi[k] = std::max(steep_hi[k], o.steep_hi[k]);
        }
    }
};

double run(double metres, double steepness) { return metres <= 0 || steepness <= 0 ? 0 : metres * steepness; }

// The beam after it crosses a wall plane through `hole`; false when none of its lines can.
bool cross(const Beam& in, int axis, double plane, const Rect& hole, Beam& out) {
    const double near_by = std::max(0.0, plane - in.hi[axis]), far_off = std::max(0.0, plane - in.lo[axis]);
    out.lo[axis] = out.hi[axis] = plane;
    for (int k = 0; k < 2; ++k) {
        const int b = (axis + 1 + k) % 3;
        out.lo[b] = std::max(hole.lo[k], in.lo[b] + run(near_by, in.least(axis, b)) - kSlack);
        out.hi[b] = std::min(hole.hi[k], in.hi[b] + run(far_off, in.most(axis, b)) + kSlack);
        if (out.lo[b] > out.hi[b]) return false;
    }
    for (int i = 0; i < 3; ++i) {
        const auto [a, b] = kPairs[i];
        const double least_a = std::max(0.0, out.lo[a] - in.hi[a] - kSlack), most_a = std::max(0.0, out.hi[a] - in.lo[a] + kSlack);
        const double least_b = std::max(0.0, out.lo[b] - in.hi[b] - kSlack), most_b = std::max(0.0, out.hi[b] - in.lo[b] + kSlack);
        out.steep_lo[i] = std::max(in.steep_lo[i], least_b / most_a);
        out.steep_hi[i] = std::min(in.steep_hi[i], least_a > 0 ? most_b / least_a : kInf);
        if (out.steep_lo[i] > out.steep_hi[i] * (1 + 1.0e-6)) return false;
    }
    return true;
}

// Follows every line out of one zone, one of the eight direction signs at a time. In one sign's order a cell is
// reached only from cells already done, so each cell is handled once.
class Follower {
public:
    Follower(const Grid& g, std::span<const Bounds> zones, const std::vector<std::vector<u32>>& in_cell)
        : g_(g), zones_(zones), in_cell_(in_cell), beams_(g.solid.size() * 3 * kBeams), live_(g.solid.size() * 3, 0) {}

    void from(u32 zone, u8* sees) {
        const Bounds& source = zones_[zone];
        for (int sign = 0; sign < 8; ++sign) follow(source, sign, sees);
    }

private:
    void follow(const Bounds& source, int sign, u8* sees) {
        std::array<std::pair<std::size_t, std::size_t>, 3> span;   // mirrored cell indices the source touches
        const auto mirrored = [&](int a) { return (sign >> a & 1) != 0; };
        for (int a = 0; a < 3; ++a) {
            span[a] = span_of(g_.edge[a], source.lo[a], source.hi[a]);
            if (mirrored(a)) span[a] = {g_.n[a] - 1 - span[a].second, g_.n[a] - 1 - span[a].first};
        }
        const auto edge = [&](int a, std::size_t k) { return mirrored(a) ? -g_.edge[a][g_.n[a] - k] : g_.edge[a][k]; };
        const auto low = [&](const Bounds& b, int a) { return mirrored(a) ? -b.hi[a] : b.lo[a]; };
        const auto high = [&](const Bounds& b, int a) { return mirrored(a) ? -b.lo[a] : b.hi[a]; };

        std::array<std::size_t, 3> m;
        for (m[2] = span[2].first; m[2] < g_.n[2]; ++m[2])
            for (m[1] = span[1].first; m[1] < g_.n[1]; ++m[1])
                for (m[0] = span[0].first; m[0] < g_.n[0]; ++m[0]) {
                    std::array<std::size_t, 3> c;
                    bool in_source = true;
                    for (int a = 0; a < 3; ++a) {
                        c[a] = mirrored(a) ? g_.n[a] - 1 - m[a] : m[a];
                        in_source &= m[a] <= span[a].second;
                    }
                    const std::size_t cell = g_.cell(c);
                    std::array<Beam, 3 * kBeams + 1> beams;
                    std::size_t count = 0;
                    for (int a = 0; a < 3; ++a) {
                        const std::size_t slot = cell * 3 + static_cast<std::size_t>(a);
                        for (std::size_t i = 0; i < live_[slot]; ++i) beams[count++] = beams_[slot * kBeams + i];
                        live_[slot] = 0;
                    }
                    if (g_.solid[cell]) continue;
                    if (in_source) {
                        Beam& b = beams[count++];
                        for (int a = 0; a < 3; ++a) {
                            b.lo[a] = std::max(low(source, a), edge(a, m[a]));
                            b.hi[a] = std::max(b.lo[a], std::min(high(source, a), edge(a, m[a] + 1)));
                        }
                        b.steep_lo = {0, 0, 0};
                        b.steep_hi = {kInf, kInf, kInf};
                    }
                    for (std::size_t i = 0; i < count; ++i) {
                        const Beam& beam = beams[i];
                        mark(beam, cell, m, edge, low, high, sees);
                        for (int a = 0; a < 3; ++a) {
                            if (m[a] + 1 == g_.n[a]) continue;
                            leave(beam, a, c, m, sign, edge);
                        }
                    }
                }
    }

    template <class Edge, class Low, class High>
    void mark(const Beam& beam, std::size_t cell, const std::array<std::size_t, 3>& m, Edge&& edge, Low&& low, High&& high, u8* sees) const {
        const std::vector<u32>& here = in_cell_[cell];
        if (std::ranges::all_of(here, [&](u32 z) { return sees[z] != 0; })) return;
        std::array<double, 3> far;
        for (int b = 0; b < 3; ++b) {
            far[b] = edge(b, m[b] + 1);
            for (int a = 0; a < 3; ++a)
                if (a != b) far[b] = std::min(far[b], beam.hi[b] + run(edge(a, m[a] + 1) - beam.lo[a], beam.most(a, b)));
        }
        for (u32 z : here) {
            if (sees[z]) continue;
            bool met = true;
            for (int a = 0; a < 3 && met; ++a)
                met = high(zones_[z], a) >= beam.lo[a] - kSlack && low(zones_[z], a) <= far[a] + kSlack;
            if (met) sees[z] = 1;
        }
    }

    template <class Edge>
    void leave(const Beam& beam, int a, const std::array<std::size_t, 3>& c, const std::array<std::size_t, 3>& m, int sign, Edge&& edge) {
        const bool back = (sign >> a & 1) != 0;
        const int u = (a + 1) % 3, v = (a + 2) % 3;
        const Face& face = g_.face[back][a][g_.face_index(a, back ? c[a] - 1 : c[a], c[u], c[v])];
        std::array<std::size_t, 3> to = c;
        to[a] = back ? c[a] - 1 : c[a] + 1;
        const std::size_t slot = g_.cell(to) * 3 + static_cast<std::size_t>(a);
        const auto pass = [&](const Rect& hole) {
            Beam out;
            if (cross(beam, a, edge(a, m[a] + 1), hole, out)) keep(slot, out);
        };
        if (face.bare) {
            pass({{edge(u, m[u]), edge(v, m[v])}, {edge(u, m[u] + 1), edge(v, m[v] + 1)}});
            return;
        }
        for (Rect hole : face.open) {
            for (int k = 0; k < 2; ++k) {
                if (!(sign >> (k == 0 ? u : v) & 1)) continue;
                const double lo = hole.lo[k];
                hole.lo[k] = -hole.hi[k];
                hole.hi[k] = -lo;
            }
            pass(hole);
        }
    }

    void keep(std::size_t slot, const Beam& beam) {
        Beam* kept = &beams_[slot * kBeams];
        if (live_[slot] < kBeams) {
            kept[live_[slot]++] = beam;
            return;
        }
        std::size_t nearest = 0;
        double      least = kInf;
        for (std::size_t i = 0; i < kBeams; ++i) {
            double gap = 0;
            for (int a = 0; a < 3; ++a) gap += std::fabs(kept[i].lo[a] - beam.lo[a]) + std::fabs(kept[i].hi[a] - beam.hi[a]);
            if (gap >= least) continue;
            least = gap;
            nearest = i;
        }
        kept[nearest].widen(beam);
    }

    const Grid&                          g_;
    std::span<const Bounds>             zones_;
    const std::vector<std::vector<u32>>& in_cell_;
    std::vector<Beam>                    beams_;
    std::vector<u8>                      live_;
};

}  // namespace

std::vector<WallPlane> wall_planes(std::span<const OracleTriangle> triangles) {
    struct Flat {
        double       at;
        WallTriangle wall;
    };
    std::vector<WallPlane> out;
    for (int a = 0; a < 3; ++a) {
        const int u = (a + 1) % 3, v = (a + 2) % 3;
        std::vector<Flat> flats;
        for (const OracleTriangle& t : triangles) {
            if (!t.occludes) continue;
            const double x[3] = {at(t.a, a), at(t.b, a), at(t.c, a)};
            const double lo = std::min({x[0], x[1], x[2]}), hi = std::max({x[0], x[1], x[2]});
            if (!(hi - lo <= kOnPlane)) continue;
            Flat f{(lo + hi) / 2, {}};
            f.wall.p = {{{at(t.a, u), at(t.a, v)}, {at(t.b, u), at(t.b, v)}, {at(t.c, u), at(t.c, v)}}};
            const auto& p = f.wall.p;
            // Along the front normal, cross(b - a, c - a).
            const double normal = (p[1][0] - p[0][0]) * (p[2][1] - p[0][1]) - (p[1][1] - p[0][1]) * (p[2][0] - p[0][0]);
            f.wall.area = std::fabs(normal) / 2;
            if (!(f.wall.area > 1.0e-6)) continue;
            f.wall.blocks[0] = t.two_sided || normal < 0;
            f.wall.blocks[1] = t.two_sided || normal > 0;
            flats.push_back(f);
        }
        std::ranges::sort(flats, {}, &Flat::at);
        for (std::size_t i = 0; i < flats.size();) {
            WallPlane plane{a};
            const double first = flats[i].at;
            for (; i < flats.size() && flats[i].at - first <= 2 * kOnPlane; ++i) {
                plane.at += flats[i].at * flats[i].wall.area;
                plane.area += flats[i].wall.area;
                plane.walls.push_back(flats[i].wall);
            }
            plane.at /= plane.area;
            out.push_back(std::move(plane));
        }
    }
    std::ranges::stable_sort(out, std::ranges::greater{}, &WallPlane::area);
    return out;
}

std::vector<u8> compute_sees(std::span<const codecs::VisibilityBox> zones, std::span<const OracleTriangle> triangles,
                             const std::vector<WallPlane>& planes, const SightOptions& opt) {
    const std::size_t n = zones.size();
    std::vector<u8> sees(n * n, planes.empty() ? 1 : 0);
    if (planes.empty() || n == 0) return sees;
    std::vector<Bounds> boxes;
    Bounds area;
    for (const codecs::VisibilityBox& z : zones) {
        const Bounds b = bounds_of(z);
        boxes.push_back(b);
        for (int a = 0; a < 3; ++a) {
            // Past the zones, so that a wall face along their border is still one of the planes.
            area.lo[a] = std::min(area.lo[a], b.lo[a] - 10 * kZoneShrink);
            area.hi[a] = std::max(area.hi[a], b.hi[a] + 10 * kZoneShrink);
        }
    }
    const Grid grid = build_grid(area, triangles, planes, opt);
    std::vector<std::vector<u32>> in_cell(grid.solid.size());
    std::vector<u8> buried(n, 1);
    for (u32 i = 0; i < n; ++i) {
        std::pair<std::size_t, std::size_t> s[3];
        for (int a = 0; a < 3; ++a) s[a] = span_of(grid.edge[a], boxes[i].lo[a], boxes[i].hi[a]);
        for (std::size_t z = s[2].first; z <= s[2].second; ++z)
            for (std::size_t y = s[1].first; y <= s[1].second; ++y)
                for (std::size_t x = s[0].first; x <= s[0].second; ++x) {
                    const std::size_t cell = grid.cell({x, y, z});
                    if (grid.solid[cell]) continue;
                    in_cell[cell].push_back(i);
                    buried[i] = 0;
                }
    }
    constexpr std::size_t kBatch = 4;
    parallel((n + kBatch - 1) / kBatch, opt.threads, [&](std::size_t batch) {
        if (opt.cancel != nullptr && opt.cancel->load()) return;
        Follower follower(grid, boxes, in_cell);
        for (std::size_t i = batch * kBatch; i < std::min(n, (batch + 1) * kBatch); ++i) follower.from(static_cast<u32>(i), &sees[i * n]);
    });
    for (std::size_t i = 0; i < n; ++i) {
        sees[i * n + i] = 1;
        if (!buried[i]) continue;   // a zone wholly inside walls has no view to go by
        for (std::size_t k = 0; k < n; ++k) sees[i * n + k] = sees[k * n + i] = 1;
    }
    return sees;
}

SplitZones split_at_walls(std::span<const codecs::VisibilityBox> boxes, const std::vector<WallPlane>& planes, const SplitOptions& opt) {
    SplitZones out;
    std::vector<codecs::VisibilityBox> sorted(boxes.begin(), boxes.end());
    const auto volume = [](const codecs::VisibilityBox& b) { return double(b.half.x) * b.half.y * b.half.z; };
    std::ranges::stable_sort(sorted, std::ranges::greater{}, volume);
    if (sorted.size() > opt.max_zones) {
        out.left.assign(sorted.begin() + opt.max_zones, sorted.end());
        sorted.resize(opt.max_zones);
    }
    const auto half = [](codecs::VisibilityBox& b, int a) -> f32& { return a == 0 ? b.half.x : a == 1 ? b.half.y : b.half.z; };
    const auto centre = [](codecs::VisibilityBox& b, int a) -> f32& { return a == 0 ? b.centre.x : a == 1 ? b.centre.y : b.centre.z; };

    // Where to cut a box: the largest wall inside it, else the middle of a side that is too long.
    constexpr double kLeastWall = 4.0;   // square metres
    struct Cut {
        int    axis{-1};
        double at{};   // along the box's own axis, from its centre
    };
    const auto cut_of = [&](codecs::VisibilityBox b) {
        Cut cut;
        const bool upright = std::fabs(b.rotation.x) + std::fabs(b.rotation.y) + std::fabs(b.rotation.z) < 1.0e-6f;
        double best = kLeastWall;
        for (const WallPlane& p : planes) {
            if (!upright || p.area <= best) break;   // largest first
            const double from_centre = p.at - centre(b, p.axis);
            if (std::fabs(from_centre) > half(b, p.axis) - opt.min_side) continue;
            const int u = (p.axis + 1) % 3, v = (p.axis + 2) % 3;
            const Rect section{{centre(b, u) - half(b, u), centre(b, v) - half(b, v)}, {centre(b, u) + half(b, u), centre(b, v) + half(b, v)}};
            double wall[2]{};
            for (const WallTriangle& w : p.walls) {
                double share = w.area;
                for (int k = 0; k < 2; ++k) {
                    const double lo = std::min({w.p[0][k], w.p[1][k], w.p[2][k]}), hi = std::max({w.p[0][k], w.p[1][k], w.p[2][k]});
                    share *= std::clamp((std::min(hi, section.hi[k]) - std::max(lo, section.lo[k])) / std::max(hi - lo, 1.0e-9), 0.0, 1.0);
                }
                for (int back = 0; back < 2; ++back) wall[back] += w.blocks[back] ? share : 0;
            }
            const double filled = std::max(wall[0], wall[1]);
            if (filled <= best * 1.001) continue;
            best = filled;
            cut = {p.axis, from_centre};
        }
        if (cut.axis >= 0) return cut;
        for (int a = 0; a < 3; ++a)
            if (half(b, a) * 2 > opt.max_side && (cut.axis < 0 || half(b, a) > half(b, cut.axis))) cut = {a, 0.0};
        return cut;
    };

    const auto smaller = [&](const codecs::VisibilityBox& a, const codecs::VisibilityBox& b) { return volume(a) < volume(b); };
    std::ranges::make_heap(sorted, smaller);
    while (!sorted.empty()) {
        std::ranges::pop_heap(sorted, smaller);
        codecs::VisibilityBox b = sorted.back();
        sorted.pop_back();
        const Cut cut = out.zones.size() + sorted.size() + 2 <= opt.max_zones ? cut_of(b) : Cut{};
        if (cut.axis < 0) {
            out.zones.push_back(b);
            continue;
        }
        for (const double side : {-1.0, 1.0}) {
            codecs::VisibilityBox part = b;
            const double outer = side * half(b, cut.axis), middle = (cut.at + outer) / 2;
            const double reach = std::fabs(outer - cut.at) / 2 + kFillPad;   // the halves overlap by the pad
            half(part, cut.axis) = static_cast<f32>(reach);
            const double axis[3] = {cut.axis == 0 ? middle : 0, cut.axis == 1 ? middle : 0, cut.axis == 2 ? middle : 0};
            const Quat& q = b.rotation;
            const double t[3] = {2 * (q.y * axis[2] - q.z * axis[1]), 2 * (q.z * axis[0] - q.x * axis[2]), 2 * (q.x * axis[1] - q.y * axis[0])};
            part.centre.x = static_cast<f32>(b.centre.x + axis[0] + q.w * t[0] + q.y * t[2] - q.z * t[1]);
            part.centre.y = static_cast<f32>(b.centre.y + axis[1] + q.w * t[1] + q.z * t[0] - q.x * t[2]);
            part.centre.z = static_cast<f32>(b.centre.z + axis[2] + q.w * t[2] + q.x * t[1] - q.y * t[0]);
            sorted.push_back(part);
            std::ranges::push_heap(sorted, smaller);
        }
    }
    return out;
}

}  // namespace echo::visbuild

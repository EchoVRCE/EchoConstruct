#include <echo/bakes/sphgeo_prepare.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <numeric>
#include <string>
#include <unordered_map>

namespace echo::bakes {
namespace {

constexpr double kEpsNormal = 1.19209e-07;
constexpr double kEpsSkin = 4.7684e-07;

using D3 = std::array<double, 3>;

D3 widen(Vec3 v) { return {v.x, v.y, v.z}; }
D3 sub(const D3& a, const D3& b) { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
double dot(const D3& a, const D3& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
// The reference's `a @ b` on float64 3-vectors is OpenBLAS ddot, an FMA chain from zero. Plain
// a*b+c*d+e*f rounds differently on ~25% of inputs and flips the odd dihedral's last f32 bit.
double blas_dot(const D3& a, const D3& b) { return std::fma(a[2], b[2], std::fma(a[1], b[1], a[0] * b[0])); }
D3 cross(const D3& a, const D3& b) {   // numpy.cross's component order
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}
// The game's form: -(u x d) rather than d x u, which rounds differently.
D3 neg_cross(const D3& u, const D3& d) {
    return {-(u[1] * d[2] - u[2] * d[1]), -(u[2] * d[0] - u[0] * d[2]), -(u[0] * d[1] - u[1] * d[0])};
}
Vec3 narrow(const D3& v) {
    return {static_cast<f32>(v[0]), static_cast<f32>(v[1]), static_cast<f32>(v[2])};
}

// numpy's pairwise summation, which np.sum uses on a contiguous float64 vector.
double pairwise_sum(const double* a, std::size_t n) {
    if (n < 8) {
        double res = 0.;
        for (std::size_t i = 0; i < n; ++i) res += a[i];
        return res;
    }
    if (n <= 128) {
        double r[8];
        for (int j = 0; j < 8; ++j) r[j] = a[j];
        std::size_t i = 8;
        for (; i < n - (n % 8); i += 8) {
            for (int j = 0; j < 8; ++j) r[j] += a[i + j];
        }
        double res = ((r[0] + r[1]) + (r[2] + r[3])) + ((r[4] + r[5]) + (r[6] + r[7]));
        for (; i < n; ++i) res += a[i];
        return res;
    }
    std::size_t n2 = n / 2;
    n2 -= n2 % 8;
    return pairwise_sum(a, n2) + pairwise_sum(a + n2, n - n2);
}

// Union of triangles that share an unordered vertex pair; root = the smallest triangle index.
void cluster(std::span<const std::array<u32, 3>> tris, PreparedGeo& out) {
    const std::size_t count = tris.size();
    std::vector<u32> parent(count);
    std::iota(parent.begin(), parent.end(), 0u);
    const auto find = [&parent](u32 x) {
        while (parent[x] != x) {
            parent[x] = parent[parent[x]];
            x = parent[x];
        }
        return x;
    };
    std::unordered_map<u64, u32> first_with_pair;
    first_with_pair.reserve(count * 2);
    for (u32 ti = 0; ti < count; ++ti) {
        const auto& t = tris[ti];
        const u32 pairs[3][2] = {{t[0], t[1]}, {t[1], t[2]}, {t[2], t[0]}};
        for (const auto& p : pairs) {
            const u64 key = (static_cast<u64>(std::min(p[0], p[1])) << 32) | std::max(p[0], p[1]);
            const auto [it, inserted] = first_with_pair.try_emplace(key, ti);
            if (inserted) continue;
            const u32 ra = find(it->second);
            const u32 rb = find(ti);
            if (ra == rb) continue;
            if (ra < rb) parent[rb] = ra;
            else parent[ra] = rb;
        }
    }
    std::vector<u32> roots(count);
    for (u32 i = 0; i < count; ++i) roots[i] = find(i);
    out.triangle_order.resize(count);
    std::iota(out.triangle_order.begin(), out.triangle_order.end(), 0u);
    std::stable_sort(out.triangle_order.begin(), out.triangle_order.end(),
                     [&roots](u32 a, u32 b) { return roots[a] < roots[b]; });

    std::vector<std::pair<u32, u32>> runs;
    std::size_t start = 0;
    for (std::size_t k = 1; k <= count; ++k) {
        if (k == count || roots[out.triangle_order[k]] != roots[out.triangle_order[start]]) {
            runs.emplace_back(static_cast<u32>(start), static_cast<u32>(k - start));
            start = k;
        }
    }
    const auto leaf = [](u32 first, u32 size) { return 0x80000000u | ((size & 0xFFFFu) << 16) | (first & 0xFFFFu); };
    if (runs.size() < 2) {
        out.clusters.push_back(runs.empty() ? leaf(0, 0) : leaf(runs[0].first, runs[0].second));
    } else {
        out.clusters.push_back(1u | ((static_cast<u32>(runs.size()) & 0x7FFFu) << 16));
        for (const auto& [first, size] : runs) out.clusters.push_back(leaf(first, size));
    }
    out.triangles.reserve(count);
    for (u32 i : out.triangle_order) out.triangles.push_back(tris[i]);
}

// PrepareEdges + PrepareEdgesData. Returns the (clear bits 0,1, clear bit 2) verdicts.
std::pair<bool, bool> prepare_edges(PreparedGeo& g) {
    struct Candidate {
        u32 va, vb, tri, slot;
    };
    const auto& tris = g.triangles;
    std::vector<Candidate> cand;
    cand.reserve(tris.size() * 3);
    for (u32 ti = 0; ti < tris.size(); ++ti) {
        const auto& t = tris[ti];
        const u32 pairs[3][2] = {{t[0], t[1]}, {t[1], t[2]}, {t[2], t[0]}};
        for (u32 slot = 0; slot < 3; ++slot) {
            cand.push_back({std::min(pairs[slot][0], pairs[slot][1]), std::max(pairs[slot][0], pairs[slot][1]), ti, slot});
        }
    }
    std::stable_sort(cand.begin(), cand.end(), [](const Candidate& a, const Candidate& b) {
        return a.vb != b.vb ? a.vb < b.vb : a.va < b.va;
    });

    g.triangle_edges.assign(tris.size(), {kNoIndex, kNoIndex, kNoIndex});
    bool clear01 = false;
    bool clear2 = false;
    for (std::size_t i = 0; i < cand.size();) {
        std::size_t j = i;
        while (j < cand.size() && cand[j].va == cand[i].va && cand[j].vb == cand[i].vb) ++j;
        const auto edge_index = static_cast<u32>(g.edges.size());
        PreparedEdge e;
        e.va = cand[i].va;
        e.vb = cand[i].vb;
        e.tri_a = cand[i].tri;
        e.slot_a = cand[i].slot;
        e.face_count = static_cast<u32>(j - i);
        for (std::size_t k = i; k < j; ++k) g.triangle_edges[cand[k].tri][cand[k].slot] = edge_index;
        if (e.face_count == 2) {
            e.tri_b = cand[i + 1].tri;
            e.slot_b = cand[i + 1].slot;
        }
        if (e.face_count > 2) clear2 = true;   // a third face leaves tri_b/slot_b at -1
        if (e.face_count == 1) clear01 = true;
        g.edges.push_back(e);
        i = j;
    }

    static constexpr u32 kOppositeCorner[3] = {2, 0, 1};
    const auto& v = g.vertices;
    for (PreparedEdge& e : g.edges) {
        const Vec3 pa = v[e.va];
        const Vec3 pb = v[e.vb];
        const Vec3 d{pb.x - pa.x, pb.y - pa.y, pb.z - pa.z};
        const f32 xx = d.x * d.x;
        const f32 yy = d.y * d.y;
        const f32 zz = d.z * d.z;
        const f32 sum = (xx + yy) + zz;
        e.length = static_cast<f32>(std::sqrt(static_cast<double>(sum)));
        e.dihedral = std::numeric_limits<f32>::infinity();
        e.opp_a = tris[e.tri_a][kOppositeCorner[e.slot_a]];
        if (e.tri_b == kNoIndex) continue;
        e.opp_b = tris[e.tri_b][kOppositeCorner[e.slot_b]];
        const D3 pA = widen(v[e.opp_a]);
        const D3 pB = widen(v[e.opp_b]);
        const D3 a = widen(pa);
        const D3 df = widen(d);
        const D3 nB = neg_cross(sub(pB, a), df);
        const D3 nA = neg_cross(sub(pA, a), df);
        const double denom = std::sqrt(std::max(blas_dot(nA, nA) * blas_dot(nB, nB), 0.0));
        const double cosv = denom > 0.0 ? blas_dot(nA, nB) / denom : 1.0;
        e.dihedral = static_cast<f32>(std::acos(std::clamp(cosv, -1.0, 1.0)));
        const D3 ab = sub(pB, pA);
        e.opp_distance = static_cast<f32>(std::sqrt(blas_dot(ab, ab)));
    }
    return {clear01, clear2};
}

// True when no interior edge passes the non-coplanarity witness (the engine then sets bit 1).
bool all_coplanar(const PreparedGeo& g) {
    for (const PreparedEdge& e : g.edges) {
        if (e.tri_b == kNoIndex) continue;
        const D3 w = sub(widen(g.vertices[e.opp_a]), widen(g.vertices[e.va]));
        const auto& t = g.triangles[e.tri_b];
        const D3 p0 = widen(g.vertices[t[0]]);
        const D3 e1 = sub(widen(g.vertices[t[1]]), p0);
        const D3 e2 = sub(widen(g.vertices[t[2]]), p0);
        const D3 n = neg_cross(e2, e1);
        const double denom = std::sqrt(blas_dot(w, w) * blas_dot(n, n));
        if (denom > 0 && blas_dot(w, n) / denom >= kEpsNormal) return false;
    }
    return true;
}

void prepare_ownership(PreparedGeo& g) {
    g.vertex_owner.assign(g.vertices.size(), 0);
    g.edge_owner.assign(g.edges.size(), 0);
    for (std::size_t ti = g.triangles.size(); ti-- > 0;) {
        const auto t = static_cast<u32>(ti);
        for (u32 k = 3; k-- > 0;) g.edge_owner[g.triangle_edges[ti][k]] = t;
        for (u32 k = 3; k-- > 0;) g.vertex_owner[g.triangles[ti][k]] = t;
    }
}

// Returns true when a vertex fan fails the engine's checks (clears bit 2).
bool prepare_adjacency(PreparedGeo& g) {
    const std::size_t vcount = g.vertices.size();
    std::vector<std::vector<u32>> v_edges(vcount);
    for (u32 e = 0; e < g.edges.size(); ++e) {
        v_edges[g.edges[e].va].push_back(e);
        v_edges[g.edges[e].vb].push_back(e);
    }
    std::vector<std::vector<u32>> v_tris(vcount);
    for (u32 ti = 0; ti < g.triangles.size(); ++ti) {
        for (u32 c : g.triangles[ti]) {
            if (v_tris[c].empty() || v_tris[c].back() != ti) v_tris[c].push_back(ti);
        }
    }

    auto& idx = g.adjacency;
    bool clear2 = false;
    g.adj_vertices.resize(vcount);
    g.adj_edges.resize(vcount);
    g.adj_triangles.resize(vcount);
    g.adj_tets.resize(vcount);
    for (u32 v = 0; v < vcount; ++v) {
        const auto start = static_cast<u32>(idx.size());
        for (u32 e : v_edges[v]) idx.push_back(g.edges[e].va ^ v ^ g.edges[e].vb);
        g.adj_vertices[v] = {start, static_cast<u32>(idx.size()) - start};
    }
    for (u32 v = 0; v < vcount; ++v) {
        const auto start = static_cast<u32>(idx.size());
        u32 boundary = 0;
        for (u32 e : v_edges[v]) {
            idx.push_back(e);
            if (g.edges[e].tri_b == kNoIndex) ++boundary;
        }
        if (boundary >= 3) clear2 = true;
        g.adj_edges[v] = {start, static_cast<u32>(idx.size()) - start};
    }
    std::vector<std::array<u32, 2>> pairs;
    for (u32 v = 0; v < vcount; ++v) {
        const auto start = static_cast<u32>(idx.size());
        pairs.clear();
        for (u32 ti : v_tris[v]) {
            idx.push_back(ti);
            const auto& t = g.triangles[ti];
            if (v == t[0]) pairs.push_back({t[1], t[2]});
            else if (v == t[1]) pairs.push_back({t[2], t[0]});
            else pairs.push_back({t[0], t[1]});
        }
        g.adj_triangles[v] = {start, static_cast<u32>(idx.size()) - start};
        // The engine's stitch loop: fold the fan's outer edges into the first pair.
        bool merged = true;
        while (merged && pairs.size() > 1) {
            merged = false;
            u32 x = pairs[0][0];
            u32 y = pairs[0][1];
            for (std::size_t k = pairs.size() - 1; k >= 1; --k) {
                const u32 a = pairs[k][0];
                const u32 b = pairs[k][1];
                bool hit = true;
                if (a == x) pairs[0][0] = b;
                else if (b == x) pairs[0][0] = a;
                else if (a == y) pairs[0][1] = b;
                else if (b == y) pairs[0][1] = a;
                else hit = false;
                if (hit) {
                    pairs.erase(pairs.begin() + static_cast<std::ptrdiff_t>(k));
                    merged = true;
                    x = pairs[0][0];
                    y = pairs[0][1];
                }
            }
        }
        if (pairs.size() >= 2) clear2 = true;
    }
    const auto total = static_cast<u32>(idx.size());
    for (auto& span : g.adj_tets) span = {total, 0};
    return clear2;
}

// Greedy 64-colour edge sets; an edge whose endpoints have used all 64 goes to set 64.
void prepare_independent_sets(PreparedGeo& g) {
    std::vector<u64> used(g.vertices.size(), 0);
    std::vector<u32> set_of(g.edges.size());
    std::vector<u32> counts;
    for (std::size_t e = 0; e < g.edges.size(); ++e) {
        const u32 va = g.edges[e].va;
        const u32 vb = g.edges[e].vb;
        const u64 mask = used[va] | used[vb];
        u32 s = 64;
        u64 bit = 0;
        if (mask != ~0ull) {
            s = static_cast<u32>(std::countr_zero(~mask));
            bit = 1ull << s;
        }
        if (counts.size() <= s) counts.resize(s + 1, 0);
        ++counts[s];
        used[va] |= bit;
        used[vb] |= bit;
        set_of[e] = s;
    }
    std::vector<u32> next(counts.size());
    u32 pos = 0;
    for (u32 s = 0; s < counts.size(); ++s) {
        g.set_spans.push_back({pos, counts[s]});
        next[s] = pos;
        pos += counts[s];
    }
    g.set_edges.assign(g.edges.size(), 0);
    for (u32 e = 0; e < g.edges.size(); ++e) g.set_edges[next[set_of[e]]++] = e;
}

void prepare_scalars(PreparedGeo& g) {
    const std::size_t vcount = g.vertices.size();
    D3 centroid{0, 0, 0};
    if (vcount != 0) {
        centroid = widen(g.vertices[0]);
        for (std::size_t i = 1; i < vcount; ++i) {
            for (int k = 0; k < 3; ++k) centroid[k] += (&g.vertices[i].x)[k];
        }
        for (double& c : centroid) c /= static_cast<double>(vcount);
    }
    g.rest.resize(vcount);
    double radius = 0.0;
    for (std::size_t i = 0; i < vcount; ++i) {
        g.rest[i] = narrow(sub(widen(g.vertices[i]), centroid));
        const D3 r = widen(g.rest[i]);
        radius = std::max(radius, std::sqrt((r[0] * r[0] + r[1] * r[1]) + r[2] * r[2]));
    }
    g.centroid = narrow(centroid);
    g.radius = static_cast<f32>(radius);

    double lo[9];
    double hi[9];
    std::fill(std::begin(lo), std::end(lo), std::numeric_limits<double>::infinity());
    std::fill(std::begin(hi), std::end(hi), -std::numeric_limits<double>::infinity());
    for (const Vec3& p : g.vertices) {
        const double x = p.x, y = p.y, z = p.z;
        const double axis[9] = {x, y, z, x + y, x + z, y + z, x - y, x - z, y - z};
        for (int k = 0; k < 9; ++k) {
            lo[k] = std::min(lo[k], axis[k]);
            hi[k] = std::max(hi[k], axis[k]);
        }
    }
    const double diagonal_margin = 0.001 * std::sqrt(2.0);
    for (int k = 0; k < 9; ++k) {
        const double margin = k < 3 ? 0.001 : diagonal_margin;
        g.kdop[k] = static_cast<f32>(lo[k] - margin);
        g.kdop[9 + k] = static_cast<f32>(hi[k] + margin);
    }

    g.volume = 0.f;
    if ((g.flags & 1u) != 0 && !g.triangles.empty()) {
        const D3 ref = widen(g.vertices[0]);
        std::vector<double> parts(g.triangles.size());
        for (std::size_t i = 0; i < g.triangles.size(); ++i) {
            const auto& t = g.triangles[i];
            const D3 p0 = sub(widen(g.vertices[t[0]]), ref);
            const D3 p1 = sub(widen(g.vertices[t[1]]), ref);
            const D3 p2 = sub(widen(g.vertices[t[2]]), ref);
            const D3 c = cross(p1, p2);
            parts[i] = dot(c, p0);
        }
        g.volume = static_cast<f32>(pairwise_sum(parts.data(), parts.size()) * 0.16667);
    }
}

std::vector<D3> face_normal_sums(const PreparedGeo& g) {
    std::vector<D3> acc(g.vertices.size(), D3{0, 0, 0});
    for (const auto& t : g.triangles) {
        const D3 a = widen(g.vertices[t[0]]);
        const D3 n = cross(sub(widen(g.vertices[t[1]]), a), sub(widen(g.vertices[t[2]]), a));
        for (u32 c : t) {
            for (int k = 0; k < 3; ++k) acc[c][k] += n[k];
        }
    }
    return acc;
}

// numpy.linalg.inv and .det as the reference's OpenBLAS computes them: getf2's left-looking LU
// (fused dots, pivot column scaled by its reciprocal), then getrs through the trsm kernels, which
// multiply by reciprocal diagonals. Reproduces numpy bit for bit on 11,742 arena_a matrices.
struct Lu {
    double a[3][3];
    int pivot[3];
};

bool lu_decompose(const double m[3][3], Lu& lu) {
    std::copy(&m[0][0], &m[0][0] + 9, &lu.a[0][0]);
    auto& a = lu.a;
    for (int j = 0; j < 3; ++j) {
        double b[3] = {a[0][j], a[1][j], a[2][j]};
        for (int i = 0; i < j; ++i) std::swap(b[i], b[lu.pivot[i]]);
        if (j == 2) b[1] -= b[0] * a[1][0];
        for (int r = j; r < 3; ++r) {
            double t = 0.0;
            for (int k = 0; k < j; ++k) t = std::fma(a[r][k], b[k], t);
            b[r] -= t;
        }
        int p = j;
        for (int r = j + 1; r < 3; ++r) {
            if (std::fabs(b[r]) > std::fabs(b[p])) p = r;
        }
        lu.pivot[j] = p;
        if (b[p] == 0.0) return false;
        for (int r = 0; r < 3; ++r) a[r][j] = b[r];
        if (p != j) {
            for (int c = 0; c <= j; ++c) std::swap(a[j][c], a[p][c]);
        }
        const double reciprocal = 1.0 / a[j][j];
        for (int r = j + 1; r < 3; ++r) a[r][j] *= reciprocal;
    }
    return true;
}

// numpy's det is sign * exp(sum log|u_ii|), not the product of the diagonal.
double lu_determinant(const Lu& lu) {
    double sign = 1.0, log_abs = 0.0;
    for (int i = 0; i < 3; ++i) {
        if (lu.pivot[i] != i) sign = -sign;
        if (lu.a[i][i] < 0.0) sign = -sign;
        log_abs += std::log(std::fabs(lu.a[i][i]));
    }
    return sign * std::exp(log_abs);
}

void lu_inverse(const Lu& lu, double inv[3][3]) {
    const auto& a = lu.a;
    for (int col = 0; col < 3; ++col) {
        double c[3] = {col == 0 ? 1.0 : 0.0, col == 1 ? 1.0 : 0.0, col == 2 ? 1.0 : 0.0};
        for (int i = 0; i < 3; ++i) std::swap(c[i], c[lu.pivot[i]]);
        c[1] = std::fma(-c[0], a[1][0], c[1]);
        c[2] -= std::fma(a[2][1], c[1], a[2][0] * c[0]);
        c[2] *= 1.0 / a[2][2];
        c[0] -= a[0][2] * c[2];
        c[1] -= a[1][2] * c[2];
        c[1] *= 1.0 / a[1][1];
        c[0] = std::fma(-c[1], a[0][1], c[0]);
        c[0] *= 1.0 / a[0][0];
        for (int r = 0; r < 3; ++r) inv[r][col] = c[r];
    }
}

void prepare_normals_and_skin(PreparedGeo& g) {
    const std::size_t vcount = g.vertices.size();
    const std::vector<D3> acc = face_normal_sums(g);
    g.normals.resize(vcount);
    for (std::size_t i = 0; i < vcount; ++i) {
        const double len = std::sqrt(blas_dot(acc[i], acc[i]));
        g.normals[i] = len > kEpsNormal ? narrow({acc[i][0] / len, acc[i][1] / len, acc[i][2] / len}) : narrow(acc[i]);
    }

    std::vector<std::array<double, 9>> frame(vcount, std::array<double, 9>{});
    for (const PreparedEdge& e : g.edges) {
        D3 d = sub(widen(g.vertices[e.vb]), widen(g.vertices[e.va]));
        const double len = std::sqrt(blas_dot(d, d));
        if (len <= 0) continue;
        for (double& c : d) c /= len;
        for (u32 v : {e.va, e.vb}) {
            for (int r = 0; r < 3; ++r) {
                for (int c = 0; c < 3; ++c) frame[v][3 * r + c] += d[r] * d[c];
            }
        }
    }
    g.skin.assign(vcount, std::array<f32, 12>{});
    for (std::size_t i = 0; i < vcount; ++i) {
        double m[3][3];
        std::copy(frame[i].begin(), frame[i].end(), &m[0][0]);
        const double len = std::sqrt(blas_dot(acc[i], acc[i]));
        if (len > kEpsSkin) {
            const D3 n{acc[i][0] / len, acc[i][1] / len, acc[i][2] / len};
            for (int r = 0; r < 3; ++r) {
                for (int c = 0; c < 3; ++c) m[r][c] += n[r] * n[c];
            }
        }
        Lu lu;
        auto& out = g.skin[i];
        if (!lu_decompose(m, lu) || std::fabs(lu_determinant(lu)) <= kEpsSkin) {
            for (int r = 0; r < 3; ++r) {
                for (int c = 0; c < 3; ++c) out[3 * r + c] = static_cast<f32>(m[c][r]);
            }
            continue;
        }
        double inv[3][3];
        lu_inverse(lu, inv);
        const D3 t = widen(g.vertices[i]);
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) out[3 * r + c] = static_cast<f32>(inv[r][c]);
            // `inv @ t` is OpenBLAS dgemv_t's 3-row tail, which GCC fused around the middle product.
            out[9 + r] = static_cast<f32>(-std::fma(inv[r][2], t[2], std::fma(inv[r][0], t[0], inv[r][1] * t[1])));
        }
    }
}

Diagnostic refusal(std::string code, std::string message) {
    return {Severity::Blocking, std::move(code), std::move(message), "SPhGeoFull", {}};
}

}  // namespace

Result<PreparedGeo> prepare_geo(std::span<const Vec3> vertices,
                                std::span<const std::array<u32, 3>> triangles) {
    if (triangles.size() >= 0x8000) {
        return Result<PreparedGeo>({refusal("BAKE.PHGEO.TOO_MANY_TRIANGLES",
                                            "a physics body holds at most 32767 triangles (u16 cluster "
                                            "packing); this one has " + std::to_string(triangles.size()))});
    }
    for (const auto& t : triangles) {
        for (u32 c : t) {
            if (c >= vertices.size()) {
                return Result<PreparedGeo>({refusal("BAKE.PHGEO.INDEX", "a triangle names vertex "
                                                    + std::to_string(c) + " of "
                                                    + std::to_string(vertices.size()))});
            }
        }
    }

    PreparedGeo g;
    g.vertices.assign(vertices.begin(), vertices.end());
    cluster(triangles, g);
    const auto [clear01, clear2_edges] = prepare_edges(g);
    g.flags = 5;
    if (clear01) g.flags &= ~3u;
    if (clear2_edges) g.flags &= ~4u;
    if (all_coplanar(g)) g.flags |= 2u;
    prepare_ownership(g);
    if (prepare_adjacency(g)) g.flags &= ~4u;
    prepare_independent_sets(g);
    prepare_scalars(g);
    prepare_normals_and_skin(g);
    return g;
}

EdgeFeatures derive_edge_features(std::span<const Vec3> vertices, std::span<const std::array<u32, 3>> triangles) {
    PreparedGeo g;
    g.vertices.assign(vertices.begin(), vertices.end());
    g.triangles.assign(triangles.begin(), triangles.end());
    prepare_edges(g);
    prepare_ownership(g);
    return {std::move(g.edges), std::move(g.triangle_edges), std::move(g.vertex_owner), std::move(g.edge_owner)};
}

}  // namespace echo::bakes

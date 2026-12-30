#include <echo/bakes/chart_plan.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <numeric>
#include <unordered_map>

namespace echo::bakes {
namespace {

struct Edge {
    u64 key{};          // its two welded corners
    u32 triangle{};
    u8  from{};         // the corner it starts at
};

struct CornerHash {
    std::size_t operator()(const std::array<u32, 6>& bits) const noexcept {
        u64 h = 1469598103934665603ull;
        for (const u32 b : bits) h = (h ^ b) * 1099511628211ull;
        return static_cast<std::size_t>(h ^ (h >> 32));
    }
};

f32 length_of(Vec3 a, Vec3 b) noexcept { return std::hypot(b.x - a.x, b.y - a.y, b.z - a.z); }

// The apex of a triangle with side lengths `ab`, `bc`, `ca`, left of the line from pa to pb.
Vec2 apex(Vec2 pa, Vec2 pb, f32 ab, f32 bc, f32 ca) noexcept {
    const f32 dx = pb.x - pa.x, dy = pb.y - pa.y, drawn = std::hypot(dx, dy);
    const Vec2 along = drawn > 0.f ? Vec2{dx / drawn, dy / drawn} : Vec2{1.f, 0.f};
    const f32 x = ab > 0.f ? (ab * ab + ca * ca - bc * bc) / (2.f * ab) : 0.f;
    const f32 y = std::sqrt(std::max(0.f, ca * ca - x * x));
    return {pa.x + along.x * x - along.y * y, pa.y + along.y * x + along.x * y};
}

}  // namespace

std::vector<Vec2> unfolded_lightmap_uvs(const BakeMesh& mesh, const Affine3x4& world) {
    const u32 vertices = mesh.vertex_count;
    std::vector<Vec2> uv(vertices);
    if (mesh.positions.size() < vertices) return uv;
    // Only the scale counts, so turned copies of an object get the same chart.
    const auto scale = [&](int c) { return std::hypot(world.m[0][c], world.m[1][c], world.m[2][c]); };
    const Vec3 size{scale(0), scale(1), scale(2)};
    const auto at = [&](u32 v) {
        const Vec3 p = mesh.positions[v];
        return Vec3{p.x * size.x, p.y * size.y, p.z * size.z};
    };

    // Vertices split only for the texture's sake stay joined here: same place, same normal.
    std::vector<u32> weld(vertices);
    std::unordered_map<std::array<u32, 6>, u32, CornerHash> first_at;
    first_at.reserve(vertices);
    const auto bits = [](f32 f) { return std::bit_cast<u32>(f + 0.f); };   // -0 is 0
    for (u32 v = 0; v < vertices; ++v) {
        const Vec3 p = mesh.positions[v], n = v < mesh.normals.size() ? mesh.normals[v] : Vec3{};
        weld[v] = first_at.emplace(std::array{bits(p.x), bits(p.y), bits(p.z), bits(n.x), bits(n.y), bits(n.z)}, v).first->second;
    }

    const u32 triangles = static_cast<u32>(mesh.indices.size() / 3);
    const auto corner = [&](u32 t, u32 c) { return mesh.indices[std::size_t{t} * 3 + c % 3]; };
    std::vector<u8> visited(triangles);
    std::vector<Edge> edges;
    edges.reserve(std::size_t{triangles} * 3);
    const auto edge_key = [&](u32 t, u32 c) {
        const auto [lo, hi] = std::minmax(weld[corner(t, c)], weld[corner(t, c + 1)]);
        return (u64{lo} << 32) | hi;
    };
    for (u32 t = 0; t < triangles; ++t) {
        visited[t] = corner(t, 0) >= vertices || corner(t, 1) >= vertices || corner(t, 2) >= vertices;
        for (u32 c = 0; c < 3 && !visited[t]; ++c) edges.push_back({edge_key(t, c), t, static_cast<u8>(c)});
    }
    std::ranges::stable_sort(edges, {}, &Edge::key);

    std::vector<u32> chart(vertices);
    std::iota(chart.begin(), chart.end(), 0u);
    const auto find = [&](u32 v) {
        while (chart[v] != v) v = chart[v] = chart[chart[v]];
        return v;
    };
    const auto join = [&](u32 a, u32 b) {
        a = find(a), b = find(b);
        chart[std::max(a, b)] = std::min(a, b);
    };
    std::vector<u8> placed(vertices);
    const auto place = [&](u32 v, Vec2 p) {
        if (!placed[v]) uv[v] = p, placed[v] = 1;
    };
    // Places what is still loose of triangle t, whose corners c and c + 1 are placed.
    const auto finish = [&](u32 t, u32 c) {
        const u32 a = corner(t, c), b = corner(t, c + 1), d = corner(t, c + 2);
        place(d, apex(uv[a], uv[b], length_of(at(a), at(b)), length_of(at(b), at(d)), length_of(at(d), at(a))));
        join(a, b), join(a, d);
    };

    std::vector<u32> open;
    // Unfolds one triangle over edge c of triangle t: one running the edge the other way, or it would fold back.
    const auto cross = [&](u32 t, u32 c, bool joined) {
        const u64 key = edge_key(t, c);
        const u32 t0 = corner(t, c), t1 = corner(t, c + 1);
        for (auto e = std::ranges::lower_bound(edges, key, {}, &Edge::key); e != edges.end() && e->key == key; ++e) {
            const u32 n = e->triangle, n0 = corner(n, e->from), n1 = corner(n, e->from + 1u);
            if (visited[n] || weld[n0] != weld[t1] || (!joined && (n0 != t1 || n1 != t0))) continue;
            visited[n] = 1;
            place(n0, uv[t1]);
            place(n1, uv[t0]);
            join(n0, t1);
            finish(n, e->from);
            open.push_back(n);
            return true;
        }
        return false;
    };
    for (u32 seed = 0; seed < triangles; ++seed) {
        if (visited[seed]) continue;
        // Lying along the leg of its squarest corner, a rectangle's chart is upright and wastes no texels.
        u32 square = 0;
        f32 best = 2.f;
        for (u32 c = 0; c < 3; ++c) {
            const Vec3 p = at(corner(seed, c)), q = at(corner(seed, c + 1)), r = at(corner(seed, c + 2));
            const f32 legs = length_of(p, q) * length_of(p, r);
            const f32 cosine = legs > 0.f ? std::fabs((q.x - p.x) * (r.x - p.x) + (q.y - p.y) * (r.y - p.y) + (q.z - p.z) * (r.z - p.z)) / legs : 1.f;
            if (cosine < best) best = cosine, square = c;
        }
        const u32 a = corner(seed, square), b = corner(seed, square + 1);
        const f32 leg = length_of(at(a), at(b));
        if (placed[b] && !placed[a]) place(a, {uv[b].x - leg, uv[b].y});
        place(a, {});
        place(b, {uv[a].x + leg, uv[a].y});
        finish(seed, square);
        visited[seed] = 1;
        open.assign(1, seed);
        // Shared vertices first, joined ones only once those are used up: a pipe is then cut where its mesh already is.
        for (std::size_t next = 0, next_joined = 0; next_joined < open.size();) {
            if (next < open.size()) {
                const u32 t = open[next++];
                for (u32 c = 0; c < 3; ++c) cross(t, c, false);
            } else {
                const u32 t = open[next_joined];
                if (!cross(t, 0, true) && !cross(t, 1, true) && !cross(t, 2, true)) ++next_joined;
            }
        }
    }

    // Side by side, a metre apart: no two charts share a coordinate.
    struct Bounds { Vec2 lo{1e30f, 1e30f}; f32 right{-1e30f}; f32 shift{}; };
    std::unordered_map<u32, Bounds> bounds;
    for (u32 v = 0; v < vertices; ++v) {
        if (!placed[v]) continue;
        Bounds& b = bounds[find(v)];
        b.lo = {std::min(b.lo.x, uv[v].x), std::min(b.lo.y, uv[v].y)};
        b.right = std::max(b.right, uv[v].x);
    }
    f32 cursor = 0.f;
    for (u32 v = 0; v < vertices; ++v) {   // a chart's root is its first vertex
        if (!placed[v] || find(v) != v) continue;
        Bounds& b = bounds[v];
        b.shift = cursor - b.lo.x;
        cursor += b.right - b.lo.x + 1.f;
    }
    for (u32 v = 0; v < vertices; ++v) {
        if (!placed[v]) continue;
        const Bounds& b = bounds[find(v)];
        uv[v] = {uv[v].x + b.shift, uv[v].y - b.lo.y};
    }
    return uv;
}

}  // namespace echo::bakes

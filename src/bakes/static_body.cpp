#include <echo/bakes/static_body.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <numeric>
#include <string>

namespace echo::bakes {
namespace {

Result<StaticBody> refuse(std::string code, std::string message) {
    return Result<StaticBody>({Diagnostic{Severity::Blocking, std::move(code), std::move(message), "SPhGeoFull", {}}});
}

// The node's DOP axes in the order StaticMultibodyHull_ reads them, each summed in f32.
std::array<f32, 9> dop_axes(Vec3 p) {
    return {p.x, p.y, p.z, p.x + p.y, p.x + p.z, p.y + p.z, p.x - p.y, p.x - p.z, p.y - p.z};
}

StaticNode node_of(std::span<const Vec3> vertices, std::size_t v0, std::size_t e0, std::size_t t0,
                   const StaticHull& hull, std::size_t edge_count) {
    StaticNode n;
    n.ranges = {static_cast<u16>(v0), static_cast<u16>(hull.vertices.size()), static_cast<u16>(e0),
                static_cast<u16>(edge_count), static_cast<u16>(t0), static_cast<u16>(hull.triangles.size())};
    n.min.fill(std::numeric_limits<f32>::infinity());
    n.max.fill(-std::numeric_limits<f32>::infinity());
    for (std::size_t v = v0; v < v0 + hull.vertices.size(); ++v) {
        const std::array<f32, 9> a = dop_axes(vertices[v]);
        for (std::size_t k = 0; k < 9; ++k) {
            n.min[k] = std::min(n.min[k], a[k]);
            n.max[k] = std::max(n.max[k], a[k]);
        }
    }
    return n;
}

}  // namespace

std::size_t static_hull_edge_count(const StaticHull& hull) {
    return derive_edge_features(hull.vertices, hull.triangles).edges.size();
}

double zone_cell_count(const Vec3& lo, const Vec3& hi) {
    const auto cells = [](f32 from, f32 to) { return std::floor((static_cast<double>(to) - from) / kZoneCellSize) + 2.0; };
    return cells(lo.x, hi.x) * cells(lo.y, hi.y) * cells(lo.z, hi.z);
}

std::vector<StaticHull> pack_static_hulls(std::span<const Vec3> positions,
                                          std::span<const std::array<u32, 3>> triangles, u64 material) {
    const auto n = static_cast<u32>(triangles.size());
    if (n == 0) return {};

    // welded[v]: the lowest-numbered referenced vertex at v's position (+0 and -0 are one position).
    std::vector<u32> welded(positions.size(), kNoIndex);
    {
        const auto bits = [](f32 f) {
            u32 b = 0;
            if (f != 0.0f) std::memcpy(&b, &f, sizeof b);
            return b;
        };
        std::vector<std::pair<std::array<u32, 3>, u32>> keyed;
        keyed.reserve(std::size_t{n} * 3);
        for (const auto& t : triangles) {
            for (u32 v : t) {
                if (welded[v] != kNoIndex) continue;
                welded[v] = v;
                keyed.push_back({{bits(positions[v].x), bits(positions[v].y), bits(positions[v].z)}, v});
            }
        }
        std::sort(keyed.begin(), keyed.end());
        for (std::size_t i = 0; i < keyed.size();) {
            std::size_t j = i;
            for (; j < keyed.size() && keyed[j].first == keyed[i].first; ++j) welded[keyed[j].second] = keyed[i].second;
            i = j;
        }
    }

    std::vector<u32> root(n);
    std::iota(root.begin(), root.end(), 0u);
    const auto find = [&](u32 t) {
        while (root[t] != t) t = root[t] = root[root[t]];
        return t;
    };
    {
        std::vector<u32> first_user(positions.size(), kNoIndex);
        for (u32 t = 0; t < n; ++t) {
            for (u32 v : triangles[t]) {
                u32& user = first_user[welded[v]];
                if (user == kNoIndex) {
                    user = t;
                    continue;
                }
                const u32 a = find(t), b = find(user);
                if (a != b) root[std::max(a, b)] = std::min(a, b);
            }
        }
    }
    // Triangles grouped by connected piece, pieces in order of their first triangle.
    std::vector<u32> piece_of(n, kNoIndex), piece_size;
    for (u32 t = 0; t < n; ++t) {
        u32& p = piece_of[find(t)];
        if (p == kNoIndex) {
            p = static_cast<u32>(piece_size.size());
            piece_size.push_back(0);
        }
        piece_of[t] = p;
        ++piece_size[p];
    }
    std::vector<u32> piece_start(piece_size.size() + 1, 0);
    for (std::size_t p = 0; p < piece_size.size(); ++p) piece_start[p + 1] = piece_start[p] + piece_size[p];
    std::vector<u32> by_piece(n);
    {
        std::vector<u32> cursor(piece_start.begin(), piece_start.end() - 1);
        for (u32 t = 0; t < n; ++t) by_piece[cursor[piece_of[t]]++] = t;
    }

    // Distinct welded vertices of a set of triangles, counted with a per-call stamp.
    std::vector<u32> stamp(positions.size(), 0);
    u32 stamp_now = 0;
    const auto count_vertices = [&](std::span<const u32> tris) {
        ++stamp_now;
        std::size_t count = 0;
        for (u32 t : tris) {
            for (u32 v : triangles[t]) {
                u32& s = stamp[welded[v]];
                if (s != stamp_now) {
                    s = stamp_now;
                    ++count;
                }
            }
        }
        return count;
    };

    // An item is what a split never cuts: a whole piece that fits one hull, or one triangle of a larger one.
    struct Item {
        u32                first, count;   // into item_tris
        std::array<f32, 3> centre;
        Vec3               lo, hi;
    };
    std::vector<u32> item_tris;
    item_tris.reserve(n);
    std::vector<Item> items;
    const auto box_of = [&](std::span<const u32> tris) {
        std::array<f32, 3> lo{std::numeric_limits<f32>::infinity(), std::numeric_limits<f32>::infinity(),
                              std::numeric_limits<f32>::infinity()};
        std::array<f32, 3> hi{-lo[0], -lo[1], -lo[2]};
        for (u32 t : tris) {
            for (u32 v : triangles[t]) {
                const Vec3 p = positions[v];
                const std::array<f32, 3> c{p.x, p.y, p.z};
                for (int a = 0; a < 3; ++a) {
                    lo[a] = std::min(lo[a], c[a]);
                    hi[a] = std::max(hi[a], c[a]);
                }
            }
        }
        return std::pair{Vec3{lo[0], lo[1], lo[2]}, Vec3{hi[0], hi[1], hi[2]}};
    };
    const auto add_item = [&](std::span<const u32> tris, Vec3 lo, Vec3 hi) {
        items.push_back({static_cast<u32>(item_tris.size()), static_cast<u32>(tris.size()),
                         {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f}, lo, hi});
        item_tris.insert(item_tris.end(), tris.begin(), tris.end());
    };
    for (std::size_t p = 0; p < piece_size.size(); ++p) {
        const std::span<const u32> tris(by_piece.data() + piece_start[p], piece_size[p]);
        const auto [lo, hi] = box_of(tris);
        if (tris.size() <= kMaxHullTriangles && count_vertices(tris) <= kMaxHullVertices
            && zone_cell_count(lo, hi) <= kMaxZoneCells) {
            add_item(tris, lo, hi);
        } else {
            for (u32 t : tris) {
                const std::span<const u32> one(&t, 1);
                const auto [tlo, thi] = box_of(one);
                add_item(one, tlo, thi);
            }
        }
    }

    std::vector<StaticHull> hulls;
    std::vector<u32> local(positions.size(), kNoIndex);
    std::vector<u32> group_tris;
    const auto gather = [&](std::size_t begin, std::size_t end) {
        group_tris.clear();
        for (std::size_t i = begin; i < end; ++i) {
            group_tris.insert(group_tris.end(), item_tris.begin() + items[i].first,
                              item_tris.begin() + items[i].first + items[i].count);
        }
    };
    const auto emit = [&] {
        std::sort(group_tris.begin(), group_tris.end());
        std::vector<u32> used;
        for (u32 t : group_tris) {
            for (u32 v : triangles[t]) used.push_back(welded[v]);
        }
        std::sort(used.begin(), used.end());
        used.erase(std::unique(used.begin(), used.end()), used.end());
        StaticHull hull;
        hull.vertices.reserve(used.size());
        for (std::size_t i = 0; i < used.size(); ++i) {
            local[used[i]] = static_cast<u32>(i);
            hull.vertices.push_back(positions[used[i]]);
        }
        for (u32 t : group_tris) {
            const auto& tri = triangles[t];
            hull.triangles.push_back({local[welded[tri[0]]], local[welded[tri[1]]], local[welded[tri[2]]]});
        }
        hull.corners.assign(group_tris.size(), {kNoIndex, kNoIndex, kNoIndex});
        hull.materials.assign(group_tris.size(), material);
        hulls.push_back(std::move(hull));
    };

    // Split a range of items along the longest axis of their centres until it fits one hull. The cut
    // gives the left side floor(k/2) of the k hulls the range needs at least, so leaves fill near the caps.
    std::vector<std::pair<std::size_t, std::size_t>> pending{{0, items.size()}};
    while (!pending.empty()) {
        const auto [begin, end] = pending.back();
        pending.pop_back();
        gather(begin, end);
        const std::size_t tri_count = group_tris.size();
        const std::size_t vertex_count = count_vertices(group_tris);
        Vec3 group_lo = items[begin].lo, group_hi = items[begin].hi;
        for (std::size_t i = begin + 1; i < end; ++i) {
            group_lo = {std::min(group_lo.x, items[i].lo.x), std::min(group_lo.y, items[i].lo.y), std::min(group_lo.z, items[i].lo.z)};
            group_hi = {std::max(group_hi.x, items[i].hi.x), std::max(group_hi.y, items[i].hi.y), std::max(group_hi.z, items[i].hi.z)};
        }
        if (end - begin == 1 || (tri_count <= kMaxHullTriangles && vertex_count <= kMaxHullVertices
                                 && zone_cell_count(group_lo, group_hi) <= kMaxZoneCells)) {
            emit();
            continue;
        }
        std::array<f32, 3> lo = items[begin].centre, hi = items[begin].centre;
        for (std::size_t i = begin + 1; i < end; ++i) {
            for (int a = 0; a < 3; ++a) {
                lo[a] = std::min(lo[a], items[i].centre[a]);
                hi[a] = std::max(hi[a], items[i].centre[a]);
            }
        }
        int axis = 0;
        for (int a = 1; a < 3; ++a) {
            if (hi[a] - lo[a] > hi[axis] - lo[axis]) axis = a;
        }
        std::sort(items.begin() + begin, items.begin() + end, [axis](const Item& a, const Item& b) {
            return a.centre[axis] != b.centre[axis] ? a.centre[axis] < b.centre[axis] : a.first < b.first;
        });
        const std::size_t k = std::max({(tri_count + kMaxHullTriangles - 1) / kMaxHullTriangles,
                                        (vertex_count + kMaxHullVertices - 1) / kMaxHullVertices, std::size_t{2}});
        const std::size_t left_share = tri_count * (k / 2) / k;
        std::size_t cut = begin, taken = 0;
        while (cut < end && taken < left_share) taken += items[cut++].count;
        cut = std::clamp(cut, begin + 1, end - 1);
        pending.push_back({cut, end});
        pending.push_back({begin, cut});
    }
    return hulls;
}

Result<StaticBody> bake_static_body(std::span<const StaticHull> hulls) {
    StaticBody body;
    std::vector<std::array<u32, 3>> triangles;
    std::vector<std::array<u32, 3>> corners;
    std::vector<std::size_t> hull_first_edge;
    for (std::size_t h = 0; h < hulls.size(); ++h) {
        const StaticHull& hull = hulls[h];
        const std::string at = "hull " + std::to_string(h);
        if (hull.corners.size() != hull.triangles.size() || hull.materials.size() != hull.triangles.size()) {
            return refuse("BAKE.STATIC.TABLES", at + "'s corner or material table does not match its triangles");
        }
        if (hull.triangles.size() > kMaxHullTriangles || hull.vertices.size() > kMaxHullVertices) {
            return refuse("BAKE.STATIC.LIMIT", at + " has " + std::to_string(hull.triangles.size()) + " triangles and "
                                                   + std::to_string(hull.vertices.size())
                                                   + " vertices; a stock hull holds at most "
                                                   + std::to_string(kMaxHullTriangles) + " and "
                                                   + std::to_string(kMaxHullVertices));
        }
        const auto v0 = static_cast<u32>(body.vertices.size());
        const auto c0 = static_cast<u32>(body.corner_directions.size());
        for (std::size_t t = 0; t < hull.triangles.size(); ++t) {
            std::array<u32, 3> tri = hull.triangles[t];
            std::array<u32, 3> corner = hull.corners[t];
            const bool any = std::any_of(corner.begin(), corner.end(), [](u32 c) { return c != kNoIndex; });
            const bool all = std::all_of(corner.begin(), corner.end(), [](u32 c) { return c != kNoIndex; });
            if (any != all) return refuse("BAKE.STATIC.CORNERS", at + " has a triangle with only some corner rows");
            for (int k = 0; k < 3; ++k) {
                if (tri[k] >= hull.vertices.size()) return refuse("BAKE.STATIC.INDEX", at + " names a vertex out of range");
                if (all && corner[k] >= hull.corner_directions.size()) {
                    return refuse("BAKE.STATIC.INDEX", at + " names a corner row out of range");
                }
                tri[k] += v0;
                if (all) corner[k] += c0;
            }
            triangles.push_back(tri);
            corners.push_back(corner);
        }
        body.vertices.insert(body.vertices.end(), hull.vertices.begin(), hull.vertices.end());
        body.corner_directions.insert(body.corner_directions.end(), hull.corner_directions.begin(),
                                      hull.corner_directions.end());
        body.materials.insert(body.materials.end(), hull.materials.begin(), hull.materials.end());
    }
    if (body.vertices.size() > kMaxBodyVertices || triangles.size() > kMaxBodyTriangles) {
        return refuse("BAKE.STATIC.LIMIT", "a level body holds at most " + std::to_string(kMaxBodyVertices)
                                               + " vertices and " + std::to_string(kMaxBodyTriangles)
                                               + " triangles; this one has " + std::to_string(body.vertices.size())
                                               + " and " + std::to_string(triangles.size()));
    }

    // Hulls share no vertex, so edges sorted over the whole body fall into hull order.
    EdgeFeatures features = derive_edge_features(body.vertices, triangles);
    if (features.edges.size() > kMaxBodyEdges) {
        return refuse("BAKE.STATIC.LIMIT", "a level body holds at most " + std::to_string(kMaxBodyEdges)
                                               + " edges; this one has " + std::to_string(features.edges.size()));
    }
    body.edges = std::move(features.edges);
    body.vertex_owner = std::move(features.vertex_owner);
    body.edge_owner = std::move(features.edge_owner);

    body.triangles.reserve(triangles.size());
    for (std::size_t t = 0; t < triangles.size(); ++t) {
        const auto& v = triangles[t];
        const auto& c = corners[t];
        const auto& e = features.triangle_edges[t];
        body.triangles.push_back({v[0], v[1], v[2], c[0], c[1], c[2], e[0], e[1], e[2], kLevelTriangleTail[0],
                                  kLevelTriangleTail[1], kLevelTriangleTail[2], kLevelTriangleTail[3]});
    }

    std::size_t v0 = 0, e0 = 0, t0 = 0;
    for (const StaticHull& hull : hulls) {
        std::size_t e_end = e0;
        while (e_end < body.edges.size() && body.edges[e_end].vb < v0 + hull.vertices.size()) ++e_end;
        if (!hull.edge_metrics.empty()) {
            if (hull.edge_metrics.size() != e_end - e0) {
                return refuse("BAKE.STATIC.TABLES", "a hull's carried edge metrics do not match its edges");
            }
            for (std::size_t e = e0; e < e_end; ++e) {
                body.edges[e].length = hull.edge_metrics[e - e0][0];
                body.edges[e].dihedral = hull.edge_metrics[e - e0][1];
                body.edges[e].opp_distance = hull.edge_metrics[e - e0][2];
            }
        }
        body.nodes.push_back(node_of(body.vertices, v0, e0, t0, hull, e_end - e0));
        v0 += hull.vertices.size();
        e0 = e_end;
        t0 += hull.triangles.size();
    }
    return body;
}

}  // namespace echo::bakes

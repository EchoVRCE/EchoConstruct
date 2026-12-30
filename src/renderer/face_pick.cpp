#include <echo/renderer/face_pick.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <numbers>
#include <unordered_map>

namespace echo::render {
namespace {

constexpr f32 kInfinity = std::numeric_limits<f32>::infinity();

inline Vec3 sub(Vec3 a, Vec3 b) noexcept { return Vec3{a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3 cross(Vec3 a, Vec3 b) noexcept {
    return Vec3{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
inline f32 dot(Vec3 a, Vec3 b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }

struct CellKey {
    i64  x, y, z;
    bool operator==(const CellKey&) const = default;
};
struct CellHash {
    std::size_t operator()(const CellKey& k) const noexcept {
        u64 h = static_cast<u64>(k.x) * 0x9E3779B97F4A7C15ull;
        h ^= static_cast<u64>(k.y) * 0xC2B2AE3D27D4EB4Full + (h << 6) + (h >> 2);
        h ^= static_cast<u64>(k.z) * 0x165667B19E3779F9ull + (h << 6) + (h >> 2);
        return static_cast<std::size_t>(h);
    }
};

f32 cos_of(f32 degrees) noexcept {
    return degrees < 0.f ? -2.f : std::cos(degrees * std::numbers::pi_v<f32> / 180.f);
}

}  // namespace

bool ray_triangle(Vec3 o, Vec3 d, Vec3 a, Vec3 b, Vec3 c, f32& t) noexcept {
    struct D3 {
        double x, y, z;
    };
    const auto sub3 = [](D3 p, D3 q) { return D3{p.x - q.x, p.y - q.y, p.z - q.z}; };
    const auto cross3 = [](D3 p, D3 q) { return D3{p.y * q.z - p.z * q.y, p.z * q.x - p.x * q.z, p.x * q.y - p.y * q.x}; };
    const auto dot3 = [](D3 p, D3 q) { return p.x * q.x + p.y * q.y + p.z * q.z; };
    const D3 dd{d.x, d.y, d.z};
    const D3 aa{a.x, a.y, a.z};
    const D3 e1 = sub3(D3{b.x, b.y, b.z}, aa);
    const D3 e2 = sub3(D3{c.x, c.y, c.z}, aa);
    const D3 p = cross3(dd, e2);
    const double det = dot3(e1, p);
    if (std::fabs(det) < 1e-12) return false;
    const double inv = 1.0 / det;
    const D3     s = sub3(D3{o.x, o.y, o.z}, aa);
    const double u = dot3(s, p) * inv;
    if (u < 0.0 || u > 1.0) return false;
    const D3     q = cross3(s, e1);
    const double v = dot3(dd, q) * inv;
    if (v < 0.0 || u + v > 1.0) return false;
    const double hit = dot3(e2, q) * inv;
    if (hit < 0.0) return false;
    t = static_cast<f32>(hit);
    return true;
}

std::shared_ptr<const ModelFaces> ModelFaces::build(std::span<const MeshVertexPNT> vertices, std::span<const u32> indices,
                                                    std::span<const MeshBatch> batches, FaceBuildOptions options) {
    const auto started = std::chrono::steady_clock::now();
    auto       out = std::make_shared<ModelFaces>();
    u32        total = 0;
    for (const MeshBatch& batch : batches) {
        const u32 count = batch.index_count / 3;
        out->draws_.push_back({total, count, batch.mesh_row, batch.row_triangle_base, batch.material});
        out->ranges_.push_back({batch.first_index, batch.index_count, batch.base_vertex});
        total += count;
    }
    out->corners_.resize(static_cast<std::size_t>(total) * 3);
    out->normals_.resize(total);
    for (std::size_t d = 0; d < batches.size(); ++d) {
        const MeshBatch& batch = batches[d];
        const FaceDraw&  draw = out->draws_[d];
        for (u32 k = 0; k < draw.triangle_count; ++k) {
            const u32 t = draw.first_triangle + k;
            for (u32 c = 0; c < 3; ++c) {
                const MeshVertexPNT& v = vertices[static_cast<std::size_t>(
                    static_cast<i64>(batch.base_vertex) + indices[batch.first_index + 3 * k + c])];
                out->corners_[3 * static_cast<std::size_t>(t) + c] = Vec3{v.pos[0], v.pos[1], v.pos[2]};
            }
            const Vec3* p = &out->corners_[3 * static_cast<std::size_t>(t)];
            const Vec3  n = cross(sub(p[1], p[0]), sub(p[2], p[0]));
            const f32   len = std::sqrt(dot(n, n));
            out->normals_[t] = len > 1e-20f && std::isfinite(len) ? Vec3{n.x / len, n.y / len, n.z / len} : Vec3{};
        }
    }
    out->build_adjacency(vertices, indices, batches, options);
    out->build_bvh();
    out->stamp_.assign(total, 0);
    out->build_ms_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    return out;
}

bool ModelFaces::built_from(std::span<const MeshBatch> batches) const noexcept {
    if (batches.size() != ranges_.size()) return false;
    for (std::size_t i = 0; i < batches.size(); ++i) {
        if (!(ranges_[i] == Range{batches[i].first_index, batches[i].index_count, batches[i].base_vertex})) return false;
    }
    return true;
}

void ModelFaces::build_adjacency(std::span<const MeshVertexPNT> vertices, std::span<const u32> indices,
                                 std::span<const MeshBatch> batches, const FaceBuildOptions& options) {
    const u32 triangles = triangle_count();
    welded_.resize(static_cast<std::size_t>(triangles) * 3);

    i64 lowest = std::numeric_limits<i64>::max();
    i64 highest = std::numeric_limits<i64>::min();
    for (std::size_t d = 0; d < batches.size(); ++d) {
        for (u32 i = 0; i < draws_[d].triangle_count * 3; ++i) {
            const i64 g = static_cast<i64>(batches[d].base_vertex) + indices[batches[d].first_index + i];
            lowest = std::min(lowest, g);
            highest = std::max(highest, g);
        }
    }
    // Welding is per source vertex: the corners that share an index share its cell lookup.
    std::vector<u32> weld_of_vertex(triangles == 0 ? 0 : static_cast<std::size_t>(highest - lowest + 1), kNone);
    std::unordered_map<CellKey, u32, CellHash> cells;
    cells.reserve(weld_of_vertex.size());
    u32 next_id = 0;
    for (std::size_t d = 0; d < batches.size(); ++d) {
        for (u32 i = 0; i < draws_[d].triangle_count * 3; ++i) {
            const i64 g = static_cast<i64>(batches[d].base_vertex) + indices[batches[d].first_index + i];
            u32&      id = weld_of_vertex[static_cast<std::size_t>(g - lowest)];
            if (id == kNone) {
                const MeshVertexPNT& v = vertices[static_cast<std::size_t>(g)];
                const bool finite = std::isfinite(v.pos[0]) && std::isfinite(v.pos[1]) && std::isfinite(v.pos[2]);
                if (!options.weld_positions || !finite) {
                    id = next_id++;
                } else {
                    const CellKey key{std::llround(v.pos[0] / kWeldMetres), std::llround(v.pos[1] / kWeldMetres),
                                      std::llround(v.pos[2] / kWeldMetres)};
                    id = cells.try_emplace(key, next_id).first->second;
                    if (id == next_id) ++next_id;
                }
            }
            welded_[3 * static_cast<std::size_t>(draws_[d].first_triangle) + i] = id;
        }
    }

    struct Edge {
        u64 key;
        u32 triangle;
        u32 draw;
    };
    std::vector<Edge> edges;
    edges.reserve(welded_.size());
    for (u32 d = 0; d < draws_.size(); ++d) {
        for (u32 t = draws_[d].first_triangle; t < draws_[d].first_triangle + draws_[d].triangle_count; ++t) {
            for (u32 c = 0; c < 3; ++c) {
                const u32 a = welded_[3 * static_cast<std::size_t>(t) + c];
                const u32 b = welded_[3 * static_cast<std::size_t>(t) + (c + 1) % 3];
                if (a == b) continue;
                edges.push_back({static_cast<u64>(std::min(a, b)) << 32 | std::max(a, b), t, d});
            }
        }
    }
    std::sort(edges.begin(), edges.end(), [](const Edge& x, const Edge& y) {
        return x.key != y.key ? x.key < y.key : x.triangle < y.triangle;
    });

    neighbour_first_.assign(static_cast<std::size_t>(triangles) + 1, 0);
    const auto each_pair = [&](auto&& visit) {
        for (std::size_t i = 0; i < edges.size();) {
            std::size_t j = i + 1;
            while (j < edges.size() && edges[j].key == edges[i].key) ++j;
            for (std::size_t p = i; p < j; ++p) {
                for (std::size_t q = p + 1; q < j; ++q) {
                    if (edges[p].draw == edges[q].draw && edges[p].triangle != edges[q].triangle) {
                        visit(edges[p].triangle, edges[q].triangle);
                    }
                }
            }
            i = j;
        }
    };
    each_pair([&](u32 a, u32 b) {
        ++neighbour_first_[a + 1];
        ++neighbour_first_[b + 1];
    });
    for (u32 t = 0; t < triangles; ++t) neighbour_first_[t + 1] += neighbour_first_[t];
    neighbours_.resize(neighbour_first_[triangles]);
    std::vector<u32> cursor(neighbour_first_.begin(), neighbour_first_.end() - 1);
    each_pair([&](u32 a, u32 b) {
        neighbours_[cursor[a]++] = b;
        neighbours_[cursor[b]++] = a;
    });
}

void ModelFaces::build_bvh() {
    const u32         triangles = triangle_count();
    std::vector<Vec3> lo(triangles), hi(triangles), centre(triangles);
    for (u32 t = 0; t < triangles; ++t) {
        const Vec3* p = &corners_[3 * static_cast<std::size_t>(t)];
        triangle_box(p[0], p[1], p[2], lo[t], hi[t], centre[t]);
    }
    bvh_.build(lo, hi, centre);
}

void ModelFaces::triangles_in_box(Vec3 lo, Vec3 hi, std::vector<u32>& out) const {
    out.clear();
    bvh_.walk_box(lo, hi, [&](u32 triangle) { out.push_back(triangle); });
}

u32 ModelFaces::draw_of(u32 triangle) const noexcept {
    const auto after = std::upper_bound(draws_.begin(), draws_.end(), triangle,
                                        [](u32 t, const FaceDraw& d) { return t < d.first_triangle; });
    return static_cast<u32>(after - draws_.begin()) - 1;
}

RowTriangle ModelFaces::row_triangle(u32 triangle) const noexcept {
    const FaceDraw& draw = draws_[draw_of(triangle)];
    return RowTriangle{draw.mesh_row, draw.row_triangle_base + (triangle - draw.first_triangle)};
}

std::array<Vec3, 3> ModelFaces::corners(u32 triangle) const noexcept {
    const Vec3* p = &corners_[3 * static_cast<std::size_t>(triangle)];
    return {p[0], p[1], p[2]};
}

std::optional<ModelFaces::Hit> ModelFaces::intersect(Vec3 origin, Vec3 dir, u32* triangle_tests) const {
    f32 best_t = kInfinity;
    u32 best = kNone;
    u32 tests = 0;
    bvh_.walk(origin, dir, best_t, [&](u32 t) {
        const Vec3* p = &corners_[3 * static_cast<std::size_t>(t)];
        f32         hit = 0.f;
        ++tests;
        if (ray_triangle(origin, dir, p[0], p[1], p[2], hit) && (hit < best_t || (hit == best_t && t < best))) {
            best_t = hit;
            best = t;
        }
    });
    if (triangle_tests != nullptr) *triangle_tests += tests;
    if (best == kNone) return std::nullopt;
    return Hit{best, best_t};
}

std::optional<ModelFaces::Hit> ModelFaces::intersect_exhaustive(Vec3 origin, Vec3 dir) const {
    f32 best_t = kInfinity;
    u32 best = kNone;
    for (u32 t = 0; t < triangle_count(); ++t) {
        const Vec3* p = &corners_[3 * static_cast<std::size_t>(t)];
        f32         hit = 0.f;
        if (ray_triangle(origin, dir, p[0], p[1], p[2], hit) && hit < best_t) {
            best_t = hit;
            best = t;
        }
    }
    if (best == kNone) return std::nullopt;
    return Hit{best, best_t};
}

u32 ModelFaces::next_stamp() const {
    if (++stamp_now_ == 0) {
        std::fill(stamp_.begin(), stamp_.end(), 0u);
        stamp_now_ = 1;
    }
    return stamp_now_;
}

bool ModelFaces::same_face(u32 triangle, Vec3 plane_normal, f32 min_cos) const noexcept {
    return min_cos < -1.f || dot(normals_[triangle], plane_normal) >= min_cos;
}

void ModelFaces::flood(std::span<const u32> seeds, Vec3 plane_normal, f32 max_degrees, std::vector<u32>& out) const {
    const f32         min_cos = cos_of(max_degrees);
    const u32         stamp = next_stamp();
    const std::size_t start = out.size();
    for (u32 seed : seeds) {
        if (seed >= triangle_count() || stamp_[seed] == stamp) continue;
        stamp_[seed] = stamp;
        out.push_back(seed);
    }
    for (std::size_t i = start; i < out.size(); ++i) {
        const u32 t = out[i];
        for (u32 k = neighbour_first_[t]; k < neighbour_first_[t + 1]; ++k) {
            const u32 n = neighbours_[k];
            if (stamp_[n] == stamp || !same_face(n, plane_normal, min_cos)) continue;
            stamp_[n] = stamp;
            out.push_back(n);
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
}

std::vector<u32> ModelFaces::face_at(u32 seed) const {
    std::vector<u32> out;
    if (seed < triangle_count()) flood(std::span<const u32>(&seed, 1), normals_[seed], kFaceDegrees, out);
    return out;
}

std::vector<u32> ModelFaces::same_material(u32 seed) const {
    std::vector<u32> out;
    if (seed >= triangle_count()) return out;
    const u32 seed_draw = draw_of(seed);
    const u64 material = draws_[seed_draw].material;
    for (u32 d = 0; d < draws_.size(); ++d) {
        // Material 0 is "no material table": only the seed's own draw is known to share it.
        if (material == 0 ? d != seed_draw : draws_[d].material != material) continue;
        for (u32 k = 0; k < draws_[d].triangle_count; ++k) out.push_back(draws_[d].first_triangle + k);
    }
    return out;
}

u32 ModelFaces::count_faces(std::span<const u32> triangles) const {
    const f32        min_cos = cos_of(kFaceDegrees);
    const u32        stamp = next_stamp();
    const auto       member = [&](u32 t) { return std::binary_search(triangles.begin(), triangles.end(), t); };
    std::vector<u32> pending;
    u32              faces = 0;
    for (u32 seed : triangles) {
        if (seed >= triangle_count() || stamp_[seed] == stamp) continue;
        ++faces;
        const Vec3 plane = normals_[seed];
        stamp_[seed] = stamp;
        pending.assign(1, seed);
        while (!pending.empty()) {
            const u32 t = pending.back();
            pending.pop_back();
            for (u32 k = neighbour_first_[t]; k < neighbour_first_[t + 1]; ++k) {
                const u32 n = neighbours_[k];
                if (stamp_[n] == stamp || !same_face(n, plane, min_cos) || !member(n)) continue;
                stamp_[n] = stamp;
                pending.push_back(n);
            }
        }
    }
    return faces;
}

void ModelFaces::boundary(std::span<const u32> triangles, std::vector<std::array<Vec3, 2>>& out) const {
    const auto member = [&](u32 t) { return std::binary_search(triangles.begin(), triangles.end(), t); };
    for (u32 t : triangles) {
        if (t >= triangle_count()) continue;
        for (u32 c = 0; c < 3; ++c) {
            const u32 a = welded_[3 * static_cast<std::size_t>(t) + c];
            const u32 b = welded_[3 * static_cast<std::size_t>(t) + (c + 1) % 3];
            bool      shared = false;
            for (u32 k = neighbour_first_[t]; k < neighbour_first_[t + 1] && !shared; ++k) {
                const u32 n = neighbours_[k];
                if (!member(n)) continue;
                for (u32 e = 0; e < 3; ++e) {
                    const u32 na = welded_[3 * static_cast<std::size_t>(n) + e];
                    const u32 nb = welded_[3 * static_cast<std::size_t>(n) + (e + 1) % 3];
                    if ((na == a && nb == b) || (na == b && nb == a)) shared = true;
                }
            }
            if (!shared) {
                out.push_back({corners_[3 * static_cast<std::size_t>(t) + c],
                               corners_[3 * static_cast<std::size_t>(t) + (c + 1) % 3]});
            }
        }
    }
}

void build_face_overlay(const ModelFaces& faces, const Affine& world, const FaceOverlay& overlay,
                        std::vector<FaceOverlayVertex>& fill, std::vector<FaceOverlayVertex>& lines) {
    fill.clear();
    lines.clear();
    const auto vertex = [&](Vec3 local, u32 rgba) {
        const Vec3 p = affine_point(world, local);
        return FaceOverlayVertex{{p.x, p.y, p.z}, rgba};
    };
    fill.reserve(overlay.selected.size() * 3);
    for (u32 t : overlay.selected) {
        if (t >= faces.triangle_count()) continue;
        for (const Vec3& corner : faces.corners(t)) fill.push_back(vertex(corner, kFaceFillRgba));
    }
    std::vector<std::array<Vec3, 2>> edges;
    faces.boundary(overlay.hovered, edges);
    lines.reserve(edges.size() * 2);
    for (const auto& edge : edges) {
        lines.push_back(vertex(edge[0], kFaceOutlineRgba));
        lines.push_back(vertex(edge[1], kFaceOutlineRgba));
    }
}

}  // namespace echo::render

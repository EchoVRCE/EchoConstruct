#include "coarse_normals.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <tuple>

namespace echo::quest {
namespace {

using V3 = std::array<float, 3>;

constexpr float kFlat = 0.966f;          // cosine of 15 degrees: a gentler edge is always smooth
constexpr float kSharp = 0.643f;         // cosine of 50 degrees: how sharp a hard edge is when the finest level has no answer
constexpr float kHonest = 0.985f;        // cosine of 10 degrees: a normal this close to the right one stays
constexpr float kSameSide = 0.5f;        // cosine between two faces that can show the same side of a surface
constexpr float kReach = 0.1f;           // how far a coarser level strays from the finest, of the model's size
constexpr float kInward = 0.5f;          // where a face is compared: this far from the edge to its middle
constexpr float kStillTurns = 0.6f;      // an edge is smooth when the finest level turns less than this part of its angle

V3    operator+(const V3& a, const V3& b) { return {a[0] + b[0], a[1] + b[1], a[2] + b[2]}; }
V3    operator-(const V3& a, const V3& b) { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
V3    operator*(const V3& a, float s) { return {a[0] * s, a[1] * s, a[2] * s}; }
float dot(const V3& a, const V3& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
V3    cross(const V3& a, const V3& b) { return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]}; }
V3    unit(const V3& a) {
    const float length = std::sqrt(dot(a, a));
    return length > 0.0f ? a * (1.0f / length) : V3{};
}
float angle(const V3& a, const V3& b) { return std::acos(std::clamp(dot(a, b), -1.0f, 1.0f)); }

// One detail level as loose triangles: three corners each, in the order of its draws' indices.
struct Surface {
    std::vector<V3> at, normal;   // per corner
    std::vector<V3> area;         // per triangle: along its face normal, twice its area long
    std::vector<V3> face;         // per triangle: the same, unit length

    V3 middle(std::size_t t) const { return (at[t * 3] + at[t * 3 + 1] + at[t * 3 + 2]) * (1.0f / 3.0f); }
};

std::optional<Surface> surface_of(const SourceModel& model, std::span<const LevelDraw> draws) {
    Surface out;
    for (const LevelDraw& d : draws) {
        const codecs::MeshResource&      res = model.image.resource;
        const u32                        buffer = res.meshes[d.mesh_row].vertex_buffer;
        const codecs::MeshVertexBuffer&  vb = res.vertex_buffers[buffer];
        const codecs::MeshVertexElement *position = vb.find(codecs::MeshUsage::Position), *normal = vb.find(codecs::MeshUsage::Normal);
        if (normal == nullptr) return std::nullopt;
        const auto bytes_of = [&](const codecs::MeshVertexElement& e, u32 corner) {
            const u32 vertex = res.draws[d.draw].first_vertex + d.mesh->vertices[corner];
            return model.image.vertex_streams[buffer].data() + vb.stream_offset[e.stream] + std::size_t{vb.vertex_size(e.stream)} * vertex + e.offset;
        };
        for (const u32 corner : d.mesh->corners) {
            V3  p;
            i16 packed[3];
            std::memcpy(p.data(), bytes_of(*position, corner), sizeof p);
            std::memcpy(packed, bytes_of(*normal, corner), sizeof packed);
            out.at.push_back(p);
            out.normal.push_back(unit({float(packed[0]), float(packed[1]), float(packed[2])}));
        }
    }
    for (std::size_t c = 0; c < out.at.size(); c += 3) {
        V3 area = cross(out.at[c + 1] - out.at[c], out.at[c + 2] - out.at[c]);
        // Either winding is in use: the side the normals are on is the outside.
        if (dot(area, out.normal[c] + out.normal[c + 1] + out.normal[c + 2]) < 0.0f) area = area * -1.0f;
        out.area.push_back(area);
        out.face.push_back(unit(area));
    }
    return out;
}

// The weights of a triangle's corners at its point nearest to `p` (Ericson, Real-Time Collision Detection, 5.1.5).
V3 nearest_on_triangle(const V3& p, const V3& a, const V3& b, const V3& c) {
    const V3    ab = b - a, ac = c - a, ap = p - a, bp = p - b, cp = p - c;
    const float d1 = dot(ab, ap), d2 = dot(ac, ap), d3 = dot(ab, bp), d4 = dot(ac, bp), d5 = dot(ab, cp), d6 = dot(ac, cp);
    if (d1 <= 0 && d2 <= 0) return {1, 0, 0};
    if (d3 >= 0 && d4 <= d3) return {0, 1, 0};
    if (d6 >= 0 && d5 <= d6) return {0, 0, 1};
    const float vc = d1 * d4 - d3 * d2, vb = d5 * d2 - d1 * d6, va = d3 * d6 - d5 * d4;
    if (vc <= 0 && d1 >= 0 && d3 <= 0) return {1 - d1 / (d1 - d3), d1 / (d1 - d3), 0};
    if (vb <= 0 && d2 >= 0 && d6 <= 0) return {1 - d2 / (d2 - d6), 0, d2 / (d2 - d6)};
    if (va <= 0 && d4 >= d3 && d5 >= d6) {
        const float w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
        return {0, 1 - w, w};
    }
    const float sum = va + vb + vc;
    return {va / sum, vb / sum, vc / sum};
}

// Finds what the finest level shows at a place, through boxes that each list the triangles touching them.
class Finest {
public:
    explicit Finest(const Surface& surface) : surface_(surface) {
        V3 hi;
        lo_.fill(std::numeric_limits<float>::max());
        hi.fill(std::numeric_limits<float>::lowest());
        for (const V3& p : surface.at)
            for (int k = 0; k < 3; ++k) {
                lo_[k] = std::min(lo_[k], p[k]);
                hi[k] = std::max(hi[k], p[k]);
            }
        const V3 size = hi - lo_;
        reach_ = kReach * std::sqrt(dot(size, size));
        box_ = std::max(reach_ / 3.0f, 1e-6f);
        for (int k = 0; k < 3; ++k) count_[k] = 1 + static_cast<int>(size[k] / box_);
        std::vector<std::pair<u32, u32>> held;
        for (u32 t = 0; t < surface.face.size(); ++t) {
            const V3 *c = &surface.at[t * 3];
            V3        from, to;
            for (int k = 0; k < 3; ++k) std::tie(from[k], to[k]) = std::minmax({c[0][k], c[1][k], c[2][k]});
            each_box(from, to, [&](u32 box) { held.emplace_back(box, t); });
        }
        std::ranges::sort(held);
        first_.assign(std::size_t(count_[0]) * count_[1] * count_[2] + 1, 0);
        for (const auto& [box, t] : held) {
            ++first_[box + 1];
            triangles_.push_back(t);
        }
        std::partial_sum(first_.begin(), first_.end(), first_.begin());
    }

    // The normal drawn nearest to `p` on a triangle that faces as `facing` does.
    std::optional<V3> normal_at(const V3& p, const V3& facing) const {
        std::optional<V3> found;
        float             nearest = reach_ * reach_;
        for (float reach = box_; !found && reach <= reach_ * 1.01f; reach *= 3.0f) {   // most answers lie close by
            nearest = reach * reach;
            each_box(p - V3{reach, reach, reach}, p + V3{reach, reach, reach}, [&](u32 box) {
                for (u32 i = first_[box]; i < first_[box + 1]; ++i) {
                    const u32 t = triangles_[i];
                    if (dot(surface_.face[t], facing) < kSameSide) continue;
                    const V3 *at = &surface_.at[t * 3], *normal = &surface_.normal[t * 3];
                    const V3  w = nearest_on_triangle(p, at[0], at[1], at[2]);
                    const V3  away = at[0] * w[0] + at[1] * w[1] + at[2] * w[2] - p;
                    if (dot(away, away) >= nearest) continue;
                    nearest = dot(away, away);
                    found = unit(normal[0] * w[0] + normal[1] * w[1] + normal[2] * w[2]);
                }
            });
        }
        return found;
    }

private:
    template <typename Visit>
    void each_box(const V3& from, const V3& to, Visit visit) const {
        std::array<int, 3> lo, hi;
        for (int k = 0; k < 3; ++k) {
            lo[k] = std::clamp(static_cast<int>(std::floor((from[k] - lo_[k]) / box_)), 0, count_[k] - 1);
            hi[k] = std::clamp(static_cast<int>(std::floor((to[k] - lo_[k]) / box_)), 0, count_[k] - 1);
        }
        for (int z = lo[2]; z <= hi[2]; ++z)
            for (int y = lo[1]; y <= hi[1]; ++y)
                for (int x = lo[0]; x <= hi[0]; ++x) visit(static_cast<u32>((z * count_[1] + y) * count_[0] + x));
    }

    const Surface&     surface_;
    V3                 lo_{};
    float              reach_{}, box_{};
    std::array<int, 3> count_{};
    std::vector<u32>   first_, triangles_;
};

// Corners in the same group share one normal.
struct Groups {
    std::vector<u32> parent;

    explicit Groups(std::size_t n) : parent(n) { std::iota(parent.begin(), parent.end(), 0u); }
    u32 of(u32 c) {
        while (parent[c] != c) c = parent[c] = parent[parent[c]];
        return c;
    }
    void join(u32 a, u32 b) { parent[of(a)] = of(b); }
};

// Whether the finest level turns from one face to the other smoothly, seen a little way in from their shared edge.
bool smooth_edge(const Surface& s, const Finest& finest, u32 a, u32 b, const V3& on_edge) {
    const float turn = dot(s.face[a], s.face[b]);
    if (turn >= kFlat) return true;
    const auto seen = [&](u32 t) { return finest.normal_at(on_edge + (s.middle(t) - on_edge) * kInward, s.face[t]); };
    const std::optional<V3> on_a = seen(a), on_b = seen(b);
    if (!on_a || !on_b) return turn >= kSharp;
    return angle(*on_a, *on_b) < kStillTurns * angle(s.face[a], s.face[b]);
}

}  // namespace

void harden_edges(const SourceModel& model, std::span<const LevelDraw> finest_draws, std::span<const LevelDraw> coarse) {
    const std::optional<Surface> surface = surface_of(model, coarse), detailed = surface_of(model, finest_draws);
    if (!surface || !detailed || detailed->at.empty()) return;
    const Surface& s = *surface;
    const Finest   finest(*detailed);

    std::map<V3, u32> place_of;   // vertices split for a seam lie at the same place, bit for bit
    std::vector<u32>  place;
    for (const V3& p : s.at) place.push_back(place_of.emplace(p, static_cast<u32>(place_of.size())).first->second);

    struct Side {
        u32 from, to, corner_from, corner_to;   // places in order, and the triangle's corners there
    };
    std::vector<Side> sides;
    for (u32 c = 0; c < s.at.size(); ++c) {
        const u32 next = c - c % 3 + (c + 1) % 3;
        if (place[c] < place[next]) sides.push_back({place[c], place[next], c, next});
        if (place[c] > place[next]) sides.push_back({place[next], place[c], next, c});
    }
    std::ranges::sort(sides, {}, [](const Side& e) { return std::tuple(e.from, e.to, e.corner_from); });
    Groups            groups(s.at.size());
    std::vector<bool> at_hard_edge(place_of.size());
    for (std::size_t i = 1; i < sides.size(); ++i) {
        const Side &a = sides[i - 1], &b = sides[i];
        if (a.from != b.from || a.to != b.to) continue;
        if (smooth_edge(s, finest, a.corner_from / 3, b.corner_from / 3, (s.at[a.corner_from] + s.at[a.corner_to]) * 0.5f)) {
            groups.join(a.corner_from, b.corner_from);
            groups.join(a.corner_to, b.corner_to);
        } else {
            at_hard_edge[a.from] = at_hard_edge[a.to] = true;
        }
    }
    std::vector<V3> sum(s.at.size());
    for (u32 c = 0; c < s.at.size(); ++c) {
        V3& into = sum[groups.of(c)];
        into = into + s.area[c / 3];
    }

    std::size_t first = 0;
    for (const LevelDraw& d : coarse) {
        DrawMesh                        split;
        std::map<std::pair<u32, u32>, u32> made;   // a vertex and the group whose normal it takes, or no group
        bool                            changed = false;
        for (std::size_t i = 0; i < d.mesh->corners.size(); ++i) {
            const u32  corner = static_cast<u32>(first + i), vertex = d.mesh->corners[i], group = groups.of(corner);
            const V3   normal = unit(sum[group]);
            const bool lies = at_hard_edge[place[corner]] && dot(normal, normal) > 0.0f && dot(normal, s.normal[corner]) < kHonest;
            const auto [it, fresh] = made.try_emplace({vertex, lies ? group : ~0u}, static_cast<u32>(split.vertices.size()));
            if (fresh) {
                split.vertices.push_back(d.mesh->vertices[vertex]);
                split.normals.push_back(lies ? normal : V3{});
            }
            split.corners.push_back(it->second);
            changed |= lies;
        }
        first += split.corners.size();
        if (changed) *d.mesh = std::move(split);
    }
}

}  // namespace echo::quest

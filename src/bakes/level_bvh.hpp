#pragma once
// The level's static occluders as a CPU BVH, shared by probe placement and the light triangulator.
// Private to the bakes module.
#include <algorithm>
#include <array>
#include <cmath>
#include <numeric>
#include <vector>

#include <echo/bakes/bake_types.hpp>
#include <echo/foundation/primitives.hpp>

namespace echo::bakes::level_geometry {

inline Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3 operator*(Vec3 a, f32 s) { return {a.x * s, a.y * s, a.z * s}; }
inline f32 dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline f32 length(Vec3 a) { return std::sqrt(dot(a, a)); }
inline Vec3 vmin(Vec3 a, Vec3 b) { return {std::min(a.x, b.x), std::min(a.y, b.y), std::min(a.z, b.z)}; }
inline Vec3 vmax(Vec3 a, Vec3 b) { return {std::max(a.x, b.x), std::max(a.y, b.y), std::max(a.z, b.z)}; }
inline f32 axis(Vec3 v, int i) { return i == 0 ? v.x : i == 1 ? v.y : v.z; }

inline Vec3 transform_point(const Affine3x4& w, Vec3 p) {
    return {w.m[0][0] * p.x + w.m[0][1] * p.y + w.m[0][2] * p.z + w.m[0][3],
            w.m[1][0] * p.x + w.m[1][1] * p.y + w.m[1][2] * p.z + w.m[1][3],
            w.m[2][0] * p.x + w.m[2][1] * p.y + w.m[2][2] * p.z + w.m[2][3]};
}

// Normals go through the cofactor matrix, signed by the determinant: the inverse transpose's direction.
inline Vec3 transform_normal(const Affine3x4& w, Vec3 n) {
    const Vec3 c0{w.m[0][0], w.m[1][0], w.m[2][0]}, c1{w.m[0][1], w.m[1][1], w.m[2][1]}, c2{w.m[0][2], w.m[1][2], w.m[2][2]};
    const Vec3 r0 = cross(c1, c2), r1 = cross(c2, c0), r2 = cross(c0, c1);
    const f32 sign = dot(c0, r0) < 0.f ? -1.f : 1.f;
    return Vec3{r0.x * n.x + r1.x * n.y + r2.x * n.z, r0.y * n.x + r1.y * n.y + r2.y * n.z,
                r0.z * n.x + r1.z * n.y + r2.z * n.z} * sign;
}

struct Tri {
    Vec3 a, e1, e2;
    Vec3 facing;   // world vertex-normal sum; zero when the mesh has no normals (counted as front)
};

struct Node {
    Vec3 lo, hi;
    u32 first{}, count{};   // count 0: interior, children at first and first + 1
};

struct Hit { f32 t{}; bool back{}; bool any{}; };

class Bvh {
public:
    explicit Bvh(std::vector<Tri> tris) : tris_(std::move(tris)) {
        if (tris_.empty()) return;
        order_.resize(tris_.size());
        std::iota(order_.begin(), order_.end(), 0u);
        centroid_.reserve(tris_.size());
        for (const Tri& t : tris_) centroid_.push_back(t.a + (t.e1 + t.e2) * (1.f / 3.f));
        nodes_.reserve(tris_.size() / 2 + 1);
        nodes_.push_back({});
        build(0, 0, static_cast<u32>(tris_.size()));
    }

    Hit closest(Vec3 from, Vec3 dir, f32 t_max) const {
        Hit hit;
        if (nodes_.empty()) return hit;
        const Vec3 inv{safe_inverse(dir.x), safe_inverse(dir.y), safe_inverse(dir.z)};
        f32 best = t_max;
        u32 stack[64];
        u32 top = 0;
        stack[top++] = 0;
        while (top > 0) {
            const Node& node = nodes_[stack[--top]];
            if (!slab(node, from, inv, best)) continue;
            if (node.count == 0) {
                if (top + 2 > 64) continue;
                stack[top++] = node.first;
                stack[top++] = node.first + 1;
                continue;
            }
            for (u32 i = node.first; i < node.first + node.count; ++i) {
                const Tri& tri = tris_[order_[i]];
                const f32 t = intersect(tri, from, dir);
                if (t > 0.f && t < best) {
                    best = t;
                    hit = {t, dot(tri.facing, dir) > 0.f, true};
                }
            }
        }
        return hit;
    }

    std::size_t size() const { return tris_.size(); }

    bool any_within(Vec3 p, f32 radius) const {
        if (nodes_.empty()) return false;
        const f32 r2 = radius * radius;
        u32 stack[64];
        u32 top = 0;
        stack[top++] = 0;
        while (top > 0) {
            const Node& node = nodes_[stack[--top]];
            const Vec3 d = vmax(vmax(node.lo - p, p - node.hi), Vec3{});
            if (dot(d, d) > r2) continue;
            if (node.count == 0) {
                if (top + 2 > 64) continue;
                stack[top++] = node.first;
                stack[top++] = node.first + 1;
                continue;
            }
            for (u32 i = node.first; i < node.first + node.count; ++i) {
                const Tri& tri = tris_[order_[i]];
                const Vec3 q = closest_on(tri, p) - p;
                if (dot(q, q) <= r2) return true;
            }
        }
        return false;
    }

private:
    static constexpr u32 kLeaf = 4;

    static f32 safe_inverse(f32 v) { return std::fabs(v) > 1e-12f ? 1.f / v : (v < 0.f ? -1e30f : 1e30f); }

    static bool slab(const Node& n, Vec3 o, Vec3 inv, f32 t_max) {
        f32 t0 = 0.f, t1 = t_max;
        for (int a = 0; a < 3; ++a) {
            f32 lo = (axis(n.lo, a) - axis(o, a)) * axis(inv, a);
            f32 hi = (axis(n.hi, a) - axis(o, a)) * axis(inv, a);
            if (lo > hi) std::swap(lo, hi);
            t0 = std::max(t0, lo);
            t1 = std::min(t1, hi);
            if (t0 > t1) return false;
        }
        return true;
    }

    static f32 intersect(const Tri& tri, Vec3 o, Vec3 d) {
        const Vec3 p = cross(d, tri.e2);
        const f32 det = dot(tri.e1, p);
        if (std::fabs(det) < 1e-12f) return -1.f;
        const f32 inv = 1.f / det;
        const Vec3 s = o - tri.a;
        const f32 u = dot(s, p) * inv;
        if (u < 0.f || u > 1.f) return -1.f;
        const Vec3 q = cross(s, tri.e1);
        const f32 v = dot(d, q) * inv;
        if (v < 0.f || u + v > 1.f) return -1.f;
        return dot(tri.e2, q) * inv;
    }

    // Ericson, Real-Time Collision Detection 5.1.5.
    static Vec3 closest_on(const Tri& tri, Vec3 p) {
        const Vec3 a = tri.a, b = tri.a + tri.e1, c = tri.a + tri.e2;
        const Vec3 ab = tri.e1, ac = tri.e2, ap = p - a;
        const f32 d1 = dot(ab, ap), d2 = dot(ac, ap);
        if (d1 <= 0.f && d2 <= 0.f) return a;
        const Vec3 bp = p - b;
        const f32 d3 = dot(ab, bp), d4 = dot(ac, bp);
        if (d3 >= 0.f && d4 <= d3) return b;
        const f32 vc = d1 * d4 - d3 * d2;
        if (vc <= 0.f && d1 >= 0.f && d3 <= 0.f) return a + ab * (d1 / (d1 - d3));
        const Vec3 cp = p - c;
        const f32 d5 = dot(ab, cp), d6 = dot(ac, cp);
        if (d6 >= 0.f && d5 <= d6) return c;
        const f32 vb = d5 * d2 - d1 * d6;
        if (vb <= 0.f && d2 >= 0.f && d6 <= 0.f) return a + ac * (d2 / (d2 - d6));
        const f32 va = d3 * d6 - d5 * d4;
        if (va <= 0.f && (d4 - d3) >= 0.f && (d5 - d6) >= 0.f) return b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));
        const f32 denom = 1.f / (va + vb + vc);
        return a + ab * (vb * denom) + ac * (vc * denom);
    }

    void build(u32 index, u32 first, u32 count) {
        Vec3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f}, clo = lo, chi = hi;
        for (u32 i = first; i < first + count; ++i) {
            const Tri& t = tris_[order_[i]];
            const Vec3 b = t.a + t.e1, c = t.a + t.e2;
            lo = vmin(lo, vmin(t.a, vmin(b, c)));
            hi = vmax(hi, vmax(t.a, vmax(b, c)));
            clo = vmin(clo, centroid_[order_[i]]);
            chi = vmax(chi, centroid_[order_[i]]);
        }
        nodes_[index].lo = lo;
        nodes_[index].hi = hi;
        const Vec3 extent = chi - clo;
        const int split = extent.x >= extent.y && extent.x >= extent.z ? 0 : extent.y >= extent.z ? 1 : 2;
        if (count <= kLeaf || axis(extent, split) <= 0.f) {
            nodes_[index].first = first;
            nodes_[index].count = count;
            return;
        }
        const u32 mid = first + count / 2;
        std::nth_element(order_.begin() + first, order_.begin() + mid, order_.begin() + first + count, [&](u32 x, u32 y) {
            const f32 cx = axis(centroid_[x], split), cy = axis(centroid_[y], split);
            return cx != cy ? cx < cy : x < y;
        });
        const u32 left = static_cast<u32>(nodes_.size());
        nodes_.push_back({});
        nodes_.push_back({});
        nodes_[index].first = left;
        nodes_[index].count = 0;
        build(left, first, mid - first);
        build(left + 1, mid, first + count - mid);
    }

    std::vector<Tri> tris_;
    std::vector<u32> order_;
    std::vector<Vec3> centroid_;
    std::vector<Node> nodes_;
};

// The level's static geometry in world space: occluder triangles for rays, every instance's bounds.
struct Layout {
    std::vector<Aabb> instance_bounds;   // parallel to BakeInputs::instances
    Aabb bounds{};
    bool any{};
    Bvh bvh{{}};
};

inline Layout layout_of(const BakeInputs& in) {
    Layout out;
    std::vector<Tri> tris;
    out.instance_bounds.reserve(in.instances.size());
    for (const BakeInstance& inst : in.instances) {
        Aabb box{{1e30f, 1e30f, 1e30f}, {-1e30f, -1e30f, -1e30f}};
        for (u32 r = inst.first_ref; r < inst.first_ref + inst.ref_count && r < in.refs.size(); ++r) {
            const u32 m = in.refs[r].mesh;
            if (m >= in.meshes.size()) continue;
            const BakeMesh& mesh = in.meshes[m];
            std::vector<Vec3> world(mesh.positions.size());
            for (std::size_t v = 0; v < world.size(); ++v) {
                world[v] = transform_point(inst.world, mesh.positions[v]);
                box.lo = vmin(box.lo, world[v]);
                box.hi = vmax(box.hi, world[v]);
            }
            if ((inst.flags & kOccluder) == 0) continue;
            const bool has_normals = mesh.normals.size() == mesh.positions.size();
            for (std::size_t i = 0; i + 2 < mesh.indices.size(); i += 3) {
                const u32 i0 = mesh.indices[i], i1 = mesh.indices[i + 1], i2 = mesh.indices[i + 2];
                if (i0 >= world.size() || i1 >= world.size() || i2 >= world.size()) continue;
                const Vec3 e1 = world[i1] - world[i0], e2 = world[i2] - world[i0];
                if (dot(cross(e1, e2), cross(e1, e2)) <= 0.f) continue;
                const Vec3 facing = has_normals ? transform_normal(inst.world, mesh.normals[i0] + mesh.normals[i1] + mesh.normals[i2])
                                                : Vec3{};
                tris.push_back({world[i0], e1, e2, facing});
            }
        }
        if (box.lo.x <= box.hi.x) {
            out.bounds = out.any ? Aabb{vmin(out.bounds.lo, box.lo), vmax(out.bounds.hi, box.hi)} : box;
            out.any = true;
        }
        out.instance_bounds.push_back(box);
    }
    out.bvh = Bvh(std::move(tris));
    return out;
}

}  // namespace echo::bakes::level_geometry

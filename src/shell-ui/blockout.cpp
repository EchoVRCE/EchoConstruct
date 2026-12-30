#include <ui/blockout.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <numbers>
#include <span>
#include <vector>

namespace echo::ui {
namespace {

constexpr std::array<std::string_view, static_cast<std::size_t>(BlockoutShape::Count)> kNames{"box", "ramp", "stairs", "cylinder",
                                                                                               "wedge", "floor", "arch"};
constexpr std::array<std::string_view, static_cast<std::size_t>(BlockoutShape::Count)> kLabels{"Box", "Ramp", "Stairs", "Cylinder",
                                                                                                "Wedge", "Floor", "Arch"};
constexpr f32 kMinLeg = 0.05f;   // an arch keeps legs and a lintel at least this thick

Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 operator*(Vec3 a, f32 k) { return {a.x * k, a.y * k, a.z * k}; }
f32  dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
Vec3 normalized(Vec3 v) {
    const f32 len = std::sqrt(dot(v, v));
    return len > 0.f ? v * (1.f / len) : v;
}
f32 cross2(Vec2 a, Vec2 b, Vec2 c) { return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x); }

// Ear clipping of a simple counter-clockwise polygon that may hold collinear corners. A collinear corner is never an
// ear, and an ear with any other corner inside or on it is skipped, so no triangle is degenerate and no edge of the
// outline is left split by a corner another face shares.
std::vector<u32> triangulate(std::span<const Vec2> points) {
    std::vector<u32> ring(points.size()), out;
    for (u32 i = 0; i < ring.size(); ++i) ring[i] = i;
    const auto inside_or_on = [&](Vec2 p, Vec2 a, Vec2 b, Vec2 c) {
        constexpr f32 eps = 1e-7f;
        return cross2(a, b, p) >= -eps && cross2(b, c, p) >= -eps && cross2(c, a, p) >= -eps;
    };
    while (ring.size() > 3) {
        const std::size_t m = ring.size();
        bool clipped = false;
        for (std::size_t i = 0; i < m && !clipped; ++i) {
            const u32 a = ring[(i + m - 1) % m], b = ring[i], c = ring[(i + 1) % m];
            if (cross2(points[a], points[b], points[c]) <= 1e-9f) continue;
            const bool blocked = std::ranges::any_of(ring, [&](u32 j) {
                return j != a && j != b && j != c && inside_or_on(points[j], points[a], points[b], points[c]);
            });
            if (blocked) continue;
            out.insert(out.end(), {a, b, c});
            ring.erase(ring.begin() + static_cast<std::ptrdiff_t>(i));
            clipped = true;
        }
        if (!clipped) return out;   // only collinear corners are left: nothing with area remains
    }
    if (cross2(points[ring[0]], points[ring[1]], points[ring[2]]) > 1e-9f) out.insert(out.end(), {ring[0], ring[1], ring[2]});
    return out;
}

struct Builder {
    model::MeshBody mesh;
    struct Chart {
        u32  first{}, count{};
        Vec2 lo{}, extent{};   // the chart's lightmap coordinates before packing, metres
    };
    std::vector<Chart> charts;

    void begin_chart() { charts.push_back({static_cast<u32>(mesh.positions.size()), 0, {}, {}}); }
    void end_chart() {
        Chart& c = charts.back();
        c.count = static_cast<u32>(mesh.positions.size()) - c.first;
        Vec2 lo{1e30f, 1e30f}, hi{-1e30f, -1e30f};
        for (u32 k = c.first; k < c.first + c.count; ++k) {
            const Vec2 uv = mesh.uv1_lightmap[k];
            lo = {std::min(lo.x, uv.x), std::min(lo.y, uv.y)};
            hi = {std::max(hi.x, uv.x), std::max(hi.y, uv.y)};
        }
        c.lo = lo;
        c.extent = {hi.x - lo.x, hi.y - lo.y};
    }
    void vertex(Vec3 p, Vec3 n, Vec3 t, Vec2 local) {
        mesh.positions.push_back(p);
        mesh.normals.push_back(n);
        mesh.tangents.push_back({t.x, t.y, t.z, -1.f});   // pictures start at the top: v grows against n x t
        mesh.uv0.push_back({local.x, -local.y});
        mesh.uv1_lightmap.push_back(local);
    }

    // A planar face; its corners may wind either way and are turned to face along `outward`.
    void polygon(std::vector<Vec3> corners, Vec3 outward) {
        Vec3 newell{};
        for (std::size_t i = 0; i < corners.size(); ++i) {
            const Vec3 a = corners[i], b = corners[(i + 1) % corners.size()];
            newell = newell + Vec3{(a.y - b.y) * (a.z + b.z), (a.z - b.z) * (a.x + b.x), (a.x - b.x) * (a.y + b.y)};
        }
        if (dot(newell, outward) < 0.f) std::ranges::reverse(corners);
        const Vec3 n = normalized(outward);
        const Vec3 t = std::abs(n.y) > 0.99f ? Vec3{1.f, 0.f, 0.f} : normalized(cross({0.f, 1.f, 0.f}, n));
        const Vec3 b = cross(n, t);
        std::vector<Vec2> flat;
        for (const Vec3& p : corners) flat.push_back({dot(p, t), dot(p, b)});
        begin_chart();
        const u32 base = static_cast<u32>(mesh.positions.size());
        for (std::size_t i = 0; i < corners.size(); ++i) vertex(corners[i], n, t, flat[i]);
        for (const u32 k : triangulate(flat)) mesh.indices.push_back(base + k);
        end_chart();
    }

    // A smooth surface between two rows of points. Each quad (near[i], near[i+1], far[i+1], far[i]) winds counter-
    // clockwise seen from outside; normals[i] is the surface normal at column i. One chart, unrolled along the rows.
    void strip(std::span<const Vec3> near_row, std::span<const Vec3> far_row, std::span<const Vec3> normals) {
        begin_chart();
        const u32 base = static_cast<u32>(mesh.positions.size());
        const std::size_t k = near_row.size();
        f32 along = 0.f;
        for (std::size_t i = 0; i < k; ++i) {
            if (i > 0) along += std::sqrt(dot(near_row[i] - near_row[i - 1], near_row[i] - near_row[i - 1]));
            const Vec3 next = near_row[std::min(i + 1, k - 1)], prev = near_row[i == 0 ? 0 : i - 1];
            const Vec3 n = normalized(normals[i]);
            Vec3 t = next - prev;
            t = normalized(t - n * dot(t, n));
            const f32 across = std::sqrt(dot(far_row[i] - near_row[i], far_row[i] - near_row[i]));
            vertex(near_row[i], n, t, {along, 0.f});
            vertex(far_row[i], n, t, {along, across});
        }
        for (u32 i = 0; i + 1 < k; ++i) {
            const u32 a = base + 2 * i, b = a + 2, c = a + 3, d = a + 1;
            mesh.indices.insert(mesh.indices.end(), {a, b, c, a, c, d});
        }
        end_chart();
    }

    void quad(Vec3 a, Vec3 b, Vec3 c, Vec3 d, Vec3 outward) { polygon({a, b, c, d}, outward); }

    // Shelf-packs the charts into the unit square, tallest first, with a gutter of 1% of the square between them.
    void pack_lightmap() {
        std::vector<std::size_t> order(charts.size());
        for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::ranges::stable_sort(order, [&](std::size_t a, std::size_t b) { return charts[a].extent.y > charts[b].extent.y; });
        f32 area = 0.f, widest = 0.f;
        for (const Chart& c : charts) {
            area += c.extent.x * c.extent.y;
            widest = std::max(widest, c.extent.x);
        }
        std::vector<Vec2> origin(charts.size());
        const auto pack = [&](f32 gutter) {
            const f32 shelf_width = std::max(widest, std::sqrt(area) * 1.25f) + 2.f * gutter;
            f32 x = gutter, y = gutter, shelf_height = 0.f;
            for (const std::size_t i : order) {
                if (x > gutter && x + charts[i].extent.x + gutter > shelf_width) {
                    x = gutter;
                    y += shelf_height + gutter;
                    shelf_height = 0.f;
                }
                origin[i] = {x, y};
                x += charts[i].extent.x + gutter;
                shelf_height = std::max(shelf_height, charts[i].extent.y);
            }
            return std::max(shelf_width, y + shelf_height + gutter);
        };
        const f32 extent = pack(pack(0.f) * 0.01f);
        for (std::size_t i = 0; i < charts.size(); ++i) {
            const Chart& c = charts[i];
            for (u32 k = c.first; k < c.first + c.count; ++k) {
                Vec2& uv = mesh.uv1_lightmap[k];
                uv = {(origin[i].x + uv.x - c.lo.x) / extent, (origin[i].y + uv.y - c.lo.y) / extent};
            }
        }
    }
};

void build_box(Builder& g, f32 w, f32 h, f32 d) {
    const f32 x = w / 2, z = d / 2;
    g.quad({-x, 0, -z}, {x, 0, -z}, {x, 0, z}, {-x, 0, z}, {0, -1, 0});
    g.quad({-x, h, -z}, {x, h, -z}, {x, h, z}, {-x, h, z}, {0, 1, 0});
    g.quad({-x, 0, -z}, {x, 0, -z}, {x, h, -z}, {-x, h, -z}, {0, 0, -1});
    g.quad({-x, 0, z}, {x, 0, z}, {x, h, z}, {-x, h, z}, {0, 0, 1});
    g.quad({-x, 0, -z}, {-x, 0, z}, {-x, h, z}, {-x, h, -z}, {-1, 0, 0});
    g.quad({x, 0, -z}, {x, 0, z}, {x, h, z}, {x, h, -z}, {1, 0, 0});
}

// Rises from y = 0 at the front (-z) to its full height at the back (+z).
void build_ramp(Builder& g, f32 w, f32 h, f32 d) {
    const f32 x = w / 2, z = d / 2;
    g.quad({-x, 0, -z}, {x, 0, -z}, {x, 0, z}, {-x, 0, z}, {0, -1, 0});
    g.quad({-x, 0, z}, {x, 0, z}, {x, h, z}, {-x, h, z}, {0, 0, 1});
    g.quad({-x, 0, -z}, {x, 0, -z}, {x, h, z}, {-x, h, z}, cross({1, 0, 0}, {0, h, d}) * -1.f);
    g.polygon({{-x, 0, -z}, {-x, 0, z}, {-x, h, z}}, {-1, 0, 0});
    g.polygon({{x, 0, -z}, {x, 0, z}, {x, h, z}}, {1, 0, 0});
}

void build_stairs(Builder& g, f32 w, f32 h, f32 d, u32 steps) {
    const f32 x = w / 2, z = d / 2;
    const auto run = [&](u32 i) { return -z + d * static_cast<f32>(i) / static_cast<f32>(steps); };
    const auto rise = [&](u32 i) { return h * static_cast<f32>(i) / static_cast<f32>(steps); };
    g.quad({-x, 0, -z}, {x, 0, -z}, {x, 0, z}, {-x, 0, z}, {0, -1, 0});
    g.quad({-x, 0, z}, {x, 0, z}, {x, h, z}, {-x, h, z}, {0, 0, 1});
    for (u32 i = 0; i < steps; ++i) {
        g.quad({-x, rise(i), run(i)}, {x, rise(i), run(i)}, {x, rise(i + 1), run(i)}, {-x, rise(i + 1), run(i)}, {0, 0, -1});
        g.quad({-x, rise(i + 1), run(i)}, {x, rise(i + 1), run(i)}, {x, rise(i + 1), run(i + 1)}, {-x, rise(i + 1), run(i + 1)}, {0, 1, 0});
    }
    // Each side is the whole staircase outline, so its edges are exactly the treads', risers', bottom's and back's.
    for (const f32 side : {-x, x}) {
        std::vector<Vec3> outline{{side, 0, -z}, {side, 0, z}, {side, h, z}};
        for (u32 i = steps; i-- > 0;) {
            outline.push_back({side, rise(i + 1), run(i)});
            if (i > 0) outline.push_back({side, rise(i), run(i)});
        }
        g.polygon(std::move(outline), {side < 0 ? -1.f : 1.f, 0, 0});
    }
}

void build_cylinder(Builder& g, f32 w, f32 h, f32 d, u32 segments) {
    std::vector<Vec3> bottom, top, normals;
    for (u32 i = 0; i <= segments; ++i) {
        // Clockwise seen from above, so each side quad winds counter-clockwise seen from outside.
        const f32 a = 2.f * std::numbers::pi_v<f32> * static_cast<f32>(i % segments) / static_cast<f32>(segments);
        const f32 c = std::cos(a), s = -std::sin(a);
        bottom.push_back({c * w / 2, 0, s * d / 2});
        top.push_back({c * w / 2, h, s * d / 2});
        normals.push_back(normalized({c / w, 0, s / d}));   // an ellipse's normal when width and depth differ
    }
    g.strip(bottom, top, normals);
    g.polygon({bottom.begin(), bottom.end() - 1}, {0, -1, 0});
    g.polygon({top.begin(), top.end() - 1}, {0, 1, 0});
}

// A right triangle in plan, its square corner at (-x, -z): a column with one diagonal face.
void build_wedge(Builder& g, f32 w, f32 h, f32 d) {
    const f32 x = w / 2, z = d / 2;
    g.polygon({{-x, 0, -z}, {x, 0, -z}, {-x, 0, z}}, {0, -1, 0});
    g.polygon({{-x, h, -z}, {x, h, -z}, {-x, h, z}}, {0, 1, 0});
    g.quad({-x, 0, -z}, {x, 0, -z}, {x, h, -z}, {-x, h, -z}, {0, 0, -1});
    g.quad({-x, 0, -z}, {-x, 0, z}, {-x, h, z}, {-x, h, -z}, {-1, 0, 0});
    g.quad({x, 0, -z}, {-x, 0, z}, {-x, h, z}, {x, h, -z}, {d, 0, w});
}

void build_arch(Builder& g, const BlockoutParams& p) {
    const f32 x = p.size.x / 2, h = p.size.y, z = p.size.z / 2;
    const f32 r = p.opening_width / 2, leg = p.opening_height - r;
    // The opening's outline from the left leg's foot, up, over the curve and down to the right leg's foot.
    std::vector<Vec2> path{{-r, 0}, {-r, leg}};
    std::vector<Vec3> path_normals{{1, 0, 0}, {1, 0, 0}};
    for (u32 j = 1; j < p.segments; ++j) {
        const f32 a = std::numbers::pi_v<f32> * (1.f - static_cast<f32>(j) / static_cast<f32>(p.segments));
        path.push_back({r * std::cos(a), leg + r * std::sin(a)});
        path_normals.push_back({-std::cos(a), -std::sin(a), 0});
    }
    path.insert(path.end(), {{r, leg}, {r, 0}});
    path_normals.insert(path_normals.end(), {{-1, 0, 0}, {-1, 0, 0}});

    std::vector<Vec3> back_row, front_row;
    for (const Vec2& q : path) {
        back_row.push_back({q.x, q.y, -z});
        front_row.push_back({q.x, q.y, z});
    }
    g.strip(back_row, front_row, path_normals);
    for (const f32 face : {-z, z}) {
        std::vector<Vec3> outline{{x, 0, face}, {x, h, face}, {-x, h, face}, {-x, 0, face}};
        for (const Vec2& q : path) outline.push_back({q.x, q.y, face});
        g.polygon(std::move(outline), {0, 0, face < 0 ? -1.f : 1.f});
    }
    g.quad({-x, h, -z}, {x, h, -z}, {x, h, z}, {-x, h, z}, {0, 1, 0});
    g.quad({-x, 0, -z}, {-x, 0, z}, {-x, h, z}, {-x, h, -z}, {-1, 0, 0});
    g.quad({x, 0, -z}, {x, 0, z}, {x, h, z}, {x, h, -z}, {1, 0, 0});
    g.quad({-x, 0, -z}, {-r, 0, -z}, {-r, 0, z}, {-x, 0, z}, {0, -1, 0});
    g.quad({r, 0, -z}, {x, 0, -z}, {x, 0, z}, {r, 0, z}, {0, -1, 0});
}

f32 clamp_size(f32 v) { return std::isfinite(v) ? std::clamp(v, kBlockoutMinSize, kBlockoutMaxSize) : kBlockoutMinSize; }

}  // namespace

bool BlockoutParams::operator==(const BlockoutParams& o) const {
    return shape == o.shape && size.x == o.size.x && size.y == o.size.y && size.z == o.size.z && steps == o.steps
           && segments == o.segments && opening_width == o.opening_width && opening_height == o.opening_height;
}

std::string_view blockout_shape_name(BlockoutShape s) {
    return s < BlockoutShape::Count ? kNames[static_cast<std::size_t>(s)] : std::string_view{};
}

std::string_view blockout_shape_label(BlockoutShape s) {
    return s < BlockoutShape::Count ? kLabels[static_cast<std::size_t>(s)] : std::string_view{};
}

std::optional<BlockoutShape> parse_blockout_shape(std::string_view name) {
    for (std::size_t i = 0; i < kNames.size(); ++i) {
        if (kNames[i] == name) return static_cast<BlockoutShape>(i);
    }
    return std::nullopt;
}

BlockoutParams default_blockout(BlockoutShape shape) {
    BlockoutParams p;
    p.shape = shape;
    switch (shape) {
        case BlockoutShape::Box:      p.size = {2.f, 2.f, 2.f}; break;
        case BlockoutShape::Ramp:     p.size = {2.f, 1.f, 4.f}; break;
        case BlockoutShape::Stairs:   p.size = {2.f, 2.f, 4.f}; p.steps = 10; break;
        case BlockoutShape::Cylinder: p.size = {2.f, 2.f, 2.f}; p.segments = 24; break;
        case BlockoutShape::Wedge:    p.size = {2.f, 2.f, 2.f}; break;
        case BlockoutShape::Floor:    p.size = {8.f, 0.2f, 8.f}; break;
        case BlockoutShape::Arch:     p.size = {3.f, 3.f, 0.5f}; p.segments = 16; p.opening_width = 1.6f; p.opening_height = 2.2f; break;
        case BlockoutShape::Count:    break;
    }
    return p;
}

BlockoutParams clamp_blockout(BlockoutParams p) {
    if (p.shape >= BlockoutShape::Count) p.shape = BlockoutShape::Box;
    p.size = {clamp_size(p.size.x), clamp_size(p.size.y), clamp_size(p.size.z)};
    p.steps = std::clamp(p.steps, 1u, kBlockoutMaxSteps);
    p.segments = std::clamp(p.segments, kBlockoutMinSegments, kBlockoutMaxSegments);
    if (!std::isfinite(p.opening_width)) p.opening_width = kMinLeg;
    if (!std::isfinite(p.opening_height)) p.opening_height = 0.f;
    if (p.shape != BlockoutShape::Arch) return p;   // only an arch has an opening to fit; other shapes keep their size
    // The opening leaves a leg each side and a lintel above, and its straight part is at least kMinLeg tall.
    p.size.x = std::max(p.size.x, 3.f * kMinLeg);
    p.opening_width = std::clamp(p.opening_width, kMinLeg, std::max(p.size.x - 2.f * kMinLeg, kMinLeg));
    const f32 lowest = p.opening_width / 2 + kMinLeg;
    p.size.y = std::max(p.size.y, lowest + kMinLeg);
    p.opening_height = std::clamp(p.opening_height, lowest, std::max(p.size.y - kMinLeg, lowest));
    return p;
}

BlockoutParams snap_blockout(BlockoutParams p, f32 grid) {
    if (grid > 0.f && std::isfinite(grid)) {
        const auto snap = [grid](f32 v) { return std::max(grid, std::round(v / grid) * grid); };
        p.size = {snap(p.size.x), snap(p.size.y), snap(p.size.z)};
        p.opening_width = snap(p.opening_width);
        p.opening_height = snap(p.opening_height);
    }
    return clamp_blockout(p);
}

model::MeshBody blockout_mesh(const BlockoutParams& params) {
    const BlockoutParams p = clamp_blockout(params);
    Builder g;
    const f32 w = p.size.x, h = p.size.y, d = p.size.z;
    switch (p.shape) {
        case BlockoutShape::Box:
        case BlockoutShape::Floor:
        case BlockoutShape::Count:    build_box(g, w, h, d); break;
        case BlockoutShape::Ramp:     build_ramp(g, w, h, d); break;
        case BlockoutShape::Stairs:   build_stairs(g, w, h, d, p.steps); break;
        case BlockoutShape::Cylinder: build_cylinder(g, w, h, d, p.segments); break;
        case BlockoutShape::Wedge:    build_wedge(g, w, h, d); break;
        case BlockoutShape::Arch:     build_arch(g, p); break;
    }
    g.pack_lightmap();
    g.mesh.submeshes.push_back({0, static_cast<u32>(g.mesh.indices.size()), {}});
    return std::move(g.mesh);
}

Aabb blockout_bounds(const BlockoutParams& params) {
    const BlockoutParams p = clamp_blockout(params);
    return {{-p.size.x / 2, 0.f, -p.size.z / 2}, {p.size.x / 2, p.size.y, p.size.z / 2}};
}

std::string write_blockout_params(const BlockoutParams& p) {
    char text[192];
    std::snprintf(text, sizeof text, "%s,%.9g,%.9g,%.9g,%u,%u,%.9g,%.9g", std::string(blockout_shape_name(p.shape)).c_str(),
                  static_cast<double>(p.size.x), static_cast<double>(p.size.y), static_cast<double>(p.size.z), p.steps, p.segments,
                  static_cast<double>(p.opening_width), static_cast<double>(p.opening_height));
    return text;
}

std::optional<BlockoutParams> parse_blockout_params(std::string_view text) {
    std::vector<std::string_view> cells;
    for (std::size_t from = 0; from <= text.size();) {
        std::size_t comma = text.find(',', from);
        if (comma == std::string_view::npos) comma = text.size();
        cells.push_back(text.substr(from, comma - from));
        from = comma + 1;
    }
    if (cells.size() != 8) return std::nullopt;
    const std::optional<BlockoutShape> shape = parse_blockout_shape(cells[0]);
    if (!shape) return std::nullopt;
    BlockoutParams p;
    p.shape = *shape;
    const auto number = [](std::string_view cell, auto& out) {
        const auto [end, ec] = std::from_chars(cell.data(), cell.data() + cell.size(), out);
        return ec == std::errc{} && end == cell.data() + cell.size();
    };
    if (!number(cells[1], p.size.x) || !number(cells[2], p.size.y) || !number(cells[3], p.size.z) || !number(cells[4], p.steps)
        || !number(cells[5], p.segments) || !number(cells[6], p.opening_width) || !number(cells[7], p.opening_height)) {
        return std::nullopt;
    }
    return clamp_blockout(p);
}

}  // namespace echo::ui

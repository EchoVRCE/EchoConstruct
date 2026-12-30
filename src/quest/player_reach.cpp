#include "player_reach.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>

#include "joined_model.hpp"

namespace echo::quest {
namespace {

using P = std::array<double, 3>;
using Cell = std::array<i64, 3>;

constexpr double kStep = 0.25;              // metres: a player fits through a gap of three
constexpr double kMostCells = 1 << 27;      // a larger map is searched in larger steps
constexpr i64    kCellsPerBlock = 4;
constexpr double kStartSearch = 2.0;        // metres: a start may touch the floor

P to_point(const Vec3& v) { return {v.x, v.y, v.z}; }

struct Grid {
    P                 origin{};
    double            step{kStep};
    Cell              size{};
    std::vector<bool> free;   // in a zone, no wall, not reached yet

    std::size_t at(const Cell& c) const { return static_cast<std::size_t>((c[2] * size[1] + c[1]) * size[0] + c[0]); }
    bool        holds(const Cell& c) const {
        return c[0] >= 0 && c[1] >= 0 && c[2] >= 0 && c[0] < size[0] && c[1] < size[1] && c[2] < size[2];
    }
    i64 cell(int axis, double value) const { return std::clamp<i64>(static_cast<i64>(std::floor((value - origin[axis]) / step)), 0, size[axis] - 1); }

    // Frees every cell whose middle is in the zone, a row at a time.
    void open(const codecs::VisibilityBox& zone) {
        const Affine place = affine_of(zone.rotation, zone.centre, {1, 1, 1}), local = inverse(place);
        const P      half = to_point(zone.half);
        P            lo, hi;
        for (int k = 0; k < 3; ++k) {
            const double reach = std::abs(place.linear[3 * k]) * half[0] + std::abs(place.linear[3 * k + 1]) * half[1] + std::abs(place.linear[3 * k + 2]) * half[2];
            lo[k] = place.offset[k] - reach;
            hi[k] = place.offset[k] + reach;
        }
        for (i64 z = cell(2, lo[2]); z <= cell(2, hi[2]); ++z)
            for (i64 y = cell(1, lo[1]); y <= cell(1, hi[1]); ++y) {
                const P start = local.point({origin[0] + 0.5 * step, origin[1] + (y + 0.5) * step, origin[2] + (z + 0.5) * step});
                double  from = 0, to = static_cast<double>(size[0] - 1);
                for (int k = 0; k < 3; ++k) {
                    const double along = local.linear[3 * k] * step;
                    if (std::abs(along) < 1e-9) {
                        if (std::abs(start[k]) > half[k]) to = -1;
                        continue;
                    }
                    const double a = (-half[k] - start[k]) / along, b = (half[k] - start[k]) / along;
                    from = std::max(from, std::min(a, b));
                    to = std::min(to, std::max(a, b));
                }
                for (i64 x = static_cast<i64>(std::ceil(from)); x <= static_cast<i64>(std::floor(to)); ++x) free[at({x, y, z})] = true;
            }
    }

    // Closes every cell the triangle passes through: a column of cells at a time, along the axis it faces most.
    void close(const codecs::Triangle& triangle) {
        std::array<P, 3> c;
        for (int k = 0; k < 3; ++k)
            for (int axis = 0; axis < 3; ++axis) c[k][axis] = (to_point(triangle[k])[axis] - origin[axis]) / step;
        P normal;
        for (int k = 0; k < 3; ++k) {
            const int a = (k + 1) % 3, b = (k + 2) % 3;
            normal[k] = (c[1][a] - c[0][a]) * (c[2][b] - c[0][b]) - (c[1][b] - c[0][b]) * (c[2][a] - c[0][a]);
        }
        const int    w = static_cast<int>(std::ranges::max_element(normal, {}, [](double n) { return std::abs(n); }) - normal.begin());
        const int    u = (w + 1) % 3, v = (w + 2) % 3;
        const double area = normal[w];
        if (std::abs(area) < 1e-12) return;
        const auto range = [&](int axis) {
            const auto [lo, hi] = std::minmax({c[0][axis], c[1][axis], c[2][axis]});
            return std::pair(std::max<i64>(0, static_cast<i64>(std::floor(lo))), std::min<i64>(size[axis] - 1, static_cast<i64>(std::floor(hi))));
        };
        const auto [u0, u1] = range(u);
        const auto [v0, v1] = range(v);
        const auto [w0, w1] = range(w);
        const double tilt = 0.5 * (std::abs(normal[u]) + std::abs(normal[v])) / std::abs(area);   // the plane's rise within half a cell
        for (i64 j = v0; j <= v1; ++j)
            for (i64 i = u0; i <= u1; ++i) {
                bool touches = true;
                for (int k = 0; k < 3 && touches; ++k) {
                    const P &    a = c[k], &b = c[(k + 1) % 3];
                    const double du = b[u] - a[u], dv = b[v] - a[v];
                    const double side = (du * (j + 0.5 - a[v]) - dv * (i + 0.5 - a[u])) * (area > 0 ? 1 : -1);
                    touches = side >= -0.5 * (std::abs(du) + std::abs(dv));
                }
                if (!touches) continue;
                const double height = c[0][w] - (normal[u] * (i + 0.5 - c[0][u]) + normal[v] * (j + 0.5 - c[0][v])) / area;
                Cell         at_cell;
                at_cell[u] = i;
                at_cell[v] = j;
                const i64 from = std::max(w0, static_cast<i64>(std::floor(height - tilt))), to = std::min(w1, static_cast<i64>(std::floor(height + tilt)));
                for (at_cell[w] = from; at_cell[w] <= to; ++at_cell[w]) free[at(at_cell)] = false;
            }
    }

    std::optional<Cell> free_near(const Vec3& start) const {
        const P             p = to_point(start);
        std::optional<Cell> best;
        double              nearest = kStartSearch;
        for (i64 z = cell(2, p[2] - kStartSearch); z <= cell(2, p[2] + kStartSearch); ++z)
            for (i64 y = cell(1, p[1] - kStartSearch); y <= cell(1, p[1] + kStartSearch); ++y)
                for (i64 x = cell(0, p[0] - kStartSearch); x <= cell(0, p[0] + kStartSearch); ++x) {
                    if (!free[at({x, y, z})]) continue;
                    const double away = std::hypot(origin[0] + (x + 0.5) * step - p[0], origin[1] + (y + 0.5) * step - p[1], origin[2] + (z + 0.5) * step - p[2]);
                    if (away >= nearest) continue;
                    nearest = away;
                    best = Cell{x, y, z};
                }
        return best;
    }
};

}  // namespace

bool stops_players(const codecs::BodyFilter& wall) {
    const codecs::CollisionMatrix stops = codecs::collision_matrix(codecs::custom_collision_spec(wall));
    return stops.blue_team && stops.orange_team && stops.no_team;
}

PlayerReach::PlayerReach(std::span<const codecs::Triangle> walls, std::span<const Vec3> starts, std::span<const codecs::VisibilityBox> zones) {
    if (zones.empty()) return;
    P lo, hi;
    lo.fill(std::numeric_limits<double>::max());
    hi.fill(std::numeric_limits<double>::lowest());
    for (const codecs::VisibilityBox& zone : zones) {
        const Affine place = affine_of(zone.rotation, zone.centre, zone.half);
        for (int k = 0; k < 3; ++k) {
            const double reach = std::abs(place.linear[3 * k]) + std::abs(place.linear[3 * k + 1]) + std::abs(place.linear[3 * k + 2]);
            lo[k] = std::min(lo[k], place.offset[k] - reach);
            hi[k] = std::max(hi[k], place.offset[k] + reach);
        }
    }
    Grid         grid;
    const double cells = (hi[0] - lo[0]) * (hi[1] - lo[1]) * (hi[2] - lo[2]) / (kStep * kStep * kStep);
    if (!std::isfinite(cells)) return;
    if (cells > kMostCells) grid.step = kStep * std::cbrt(cells / kMostCells);
    grid.origin = origin_ = lo;
    block_ = grid.step * kCellsPerBlock;
    for (int k = 0; k < 3; ++k) {
        blocks_[k] = std::max<i64>(1, static_cast<i64>(std::ceil((hi[k] - lo[k]) / block_)));
        grid.size[k] = blocks_[k] * kCellsPerBlock;
    }
    grid.free.resize(static_cast<std::size_t>(grid.size[0] * grid.size[1] * grid.size[2]));
    for (const codecs::VisibilityBox& zone : zones) grid.open(zone);
    for (const codecs::Triangle& wall : walls) grid.close(wall);

    reached_.resize(static_cast<std::size_t>(blocks_[0] * blocks_[1] * blocks_[2]));
    const auto reach = [&](const Cell& c) {
        grid.free[grid.at(c)] = false;
        reached_[static_cast<std::size_t>((c[2] / kCellsPerBlock * blocks_[1] + c[1] / kCellsPerBlock) * blocks_[0] + c[0] / kCellsPerBlock)] = true;
    };
    std::vector<Cell> front, next;
    for (const Vec3& start : starts)
        if (const std::optional<Cell> cell = grid.free_near(start)) {
            reach(*cell);
            front.push_back(*cell);
        }
    from_starts_ = !front.empty();
    if (!from_starts_) {
        for (i64 z = 0; z < grid.size[2]; ++z)
            for (i64 y = 0; y < grid.size[1]; ++y)
                for (i64 x = 0; x < grid.size[0]; ++x)
                    if (grid.free[grid.at({x, y, z})]) reach({x, y, z});
    }
    while (!front.empty()) {
        next.clear();
        for (const Cell& c : front)
            for (int side = 0; side < 6; ++side) {
                Cell beside = c;
                beside[side / 2] += side % 2 == 0 ? 1 : -1;
                if (!grid.holds(beside) || !grid.free[grid.at(beside)]) continue;
                reach(beside);
                next.push_back(beside);
            }
        front.swap(next);
    }

    for (i64 z = 0; z < blocks_[2]; ++z)
        for (i64 y = 0; y < blocks_[1]; ++y)
            for (i64 x = 0; x < blocks_[0]; ++x) {
                if (!holds({x, y, z})) continue;
                if (holds({x - 1, y, z}) && holds({x + 1, y, z}) && holds({x, y - 1, z}) && holds({x, y + 1, z}) && holds({x, y, z - 1}) && holds({x, y, z + 1})) continue;
                edge_.push_back({lo[0] + x * block_, lo[1] + y * block_, lo[2] + z * block_});
            }
}

bool PlayerReach::reaches(const std::array<double, 3>& point) const {
    if (reached_.empty()) return true;
    std::array<i64, 3> block;
    for (int k = 0; k < 3; ++k) block[k] = static_cast<i64>(std::floor((point[k] - origin_[k]) / block_));
    return holds(block);
}

bool PlayerReach::holds(std::array<i64, 3> b) const {
    for (int k = 0; k < 3; ++k)
        if (b[k] < 0 || b[k] >= blocks_[k]) return false;
    return reached_[static_cast<std::size_t>((b[2] * blocks_[1] + b[1]) * blocks_[0] + b[0])];
}

double PlayerReach::distance(const std::array<double, 3>& point) const {
    if (edge_.empty()) return 0;
    Cell block;
    for (int k = 0; k < 3; ++k) block[k] = static_cast<i64>(std::floor((point[k] - origin_[k]) / block_));
    if (holds(block)) return 0;
    double nearest = std::numeric_limits<double>::max();
    for (const std::array<double, 3>& low : edge_) {
        double sum = 0;
        for (int k = 0; k < 3; ++k) {
            const double away = std::max({low[k] - point[k], point[k] - low[k] - block_, 0.0});
            sum += away * away;
        }
        nearest = std::min(nearest, sum);
    }
    return std::sqrt(nearest);
}

}  // namespace echo::quest

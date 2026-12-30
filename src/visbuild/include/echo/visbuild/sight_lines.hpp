#pragma once
// Which zones can see each other, worked out from the openings between walls (Q5). Nothing is sampled: a pair is
// hidden only when no straight line can pass from one zone to the other.
//
// The large axis-aligned wall faces cut space into cells. A cell face lets sight through wherever the wall triangles
// lying on it do not cover it, and everything inside a cell lets sight through. For each zone the straight lines
// leaving it are followed from cell to cell through those openings; the bounds kept for them (where they cross, how
// steep they are) only ever widen. So walls at an angle, detailed shapes and dropped small faces hide nothing.
#include <array>
#include <atomic>
#include <span>
#include <vector>

#include <echo/codecs/visibility_resource.hpp>
#include <echo/visbuild/segment_oracle.hpp>

namespace echo::visbuild {

struct SightOptions {
    f32 grid{0.25f};              // openings are found, and widened, by this step
    u32 max_planes{64};           // wall planes kept per axis, largest wall area first
    u32 max_cells{32768};
    u32 threads{0};               // 0: every core but one, at most 8
    const std::atomic<bool>* cancel{};   // once true, compute_sees soon returns, and its answer means nothing
};

struct WallTriangle {
    std::array<std::array<double, 2>, 3> p{};   // on the plane, in (axis + 1, axis + 2) order
    double area{};
    bool   blocks[2]{};                         // sight travelling towards +axis, towards -axis
};
struct WallPlane {
    int                       axis{};
    double                    at{};
    double                    area{};
    std::vector<WallTriangle> walls;
};

// The axis-aligned wall planes of the triangles that may hide things, largest wall area first.
std::vector<WallPlane> wall_planes(std::span<const OracleTriangle> triangles);

// n x n bytes, [from * n + to]: 0 only when `to` is proven hidden from `from`.
std::vector<u8> compute_sees(std::span<const codecs::VisibilityBox> zones, std::span<const OracleTriangle> triangles,
                             const std::vector<WallPlane>& planes, const SightOptions& = {});

struct SplitOptions {
    f32 max_side{24.f};
    f32 min_side{1.5f};
    u32 max_zones{128};
};
// Splits boxes along the walls that cross them, then wherever a side is still too long. Boxes past max_zones, the
// smallest first, come back unsplit in `left`.
struct SplitZones {
    std::vector<codecs::VisibilityBox> zones, left;
};
SplitZones split_at_walls(std::span<const codecs::VisibilityBox> boxes, const std::vector<WallPlane>& planes, const SplitOptions& = {});

}  // namespace echo::visbuild

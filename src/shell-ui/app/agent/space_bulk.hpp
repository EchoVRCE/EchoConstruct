#pragma once
// The bulk `space` queries: grid (many rays in one query), visible (what a view cone sees), holes (coverage misses
// over a grid) and overlaps (duplicates, two meshes in one box, props poking through a surface).
#include <functional>
#include <span>
#include <string>

#include "agent/drawn_geometry.hpp"
#include "agent/json_util.hpp"
#include "agent/spatial.hpp"

namespace echo::agent {

inline constexpr u32 kMaxGridCells = 16384;   // one grid or ray list
inline constexpr u32 kMaxBulkRays = 65536;    // one read, across its bulk queries

using CastFn = std::function<std::optional<RayHit>(Vec3 origin, Vec3 dir, f32 max)>;

struct BulkContext {
    const SceneSnapshot&  snap;
    const SpatialQueries& sq;
    const CastFn&         cast;           // the query's `against`, with its exclusions
    std::string           against_used;
    const DrawnGeometry*  drawn;          // null off the main thread
    u32&                  rays_used;
};

bool is_bulk_query(std::string_view kind) noexcept;
// Their `against` defaults to visual (ids, kinds and materials come with drawn hits).
Result<Json> run_bulk_query(const Json& q, const BulkContext&);

// must-fail arms
inline bool g_mutant_grid_half_cell = false;     // grid origins shifted half a cell
inline bool g_mutant_holes_no_findings = false;  // misses counted, findings dropped
inline bool g_mutant_overlap_no_dups = false;    // duplicates never compare equal

}  // namespace echo::agent

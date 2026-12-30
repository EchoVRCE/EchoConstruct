#pragma once
// Placement relations (MCP_DESIGN 11.4) and symmetry (11.5). Everything here is a pure function of a snapshot, so it
// runs on a worker and A3's place / mirror / array / scatter executors call it with the batch-local post-state.
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "agent/json_util.hpp"
#include "agent/scene_index.hpp"
#include "agent/spatial.hpp"

namespace echo::agent {

// The box a placed object occupies: `half` extents (local, before yaw) and the pivot's offset from the box's
// bottom-centre (MCP_DESIGN 11.1 reports pivots that way).
struct Footprint {
    Vec3 half{0.5f, 0.5f, 0.5f};
    Vec3 pivot{};
};

struct PlacementResidual {
    bool                     satisfied{true};
    f32                      moved_m{};   // from the anchor to the pose
    std::vector<std::string> unmet;
};

struct PlacedPose {
    Vec3               pos{};    // the pivot, world space
    Quat               rot{};
    f32                yaw{};    // degrees
    std::string        model;    // m:<hex> of the model drawn; empty for a marker kind
    std::optional<u32> source_row;
    PlacementResidual  residual;
};

struct Relation {  // parsed §11.4
    enum class On : u8 { None, Floor, Row };
    std::optional<Vec3>               at;
    std::optional<Vec3>               near;
    std::optional<u32>                near_row;
    f32                               dist{};
    std::optional<std::pair<Vec3, Vec3>> between;
    f32                               t{0.5f};
    On                                on{On::None};
    std::optional<u32>                on_row;
    std::vector<u32>                  on_tree;   // on:<id>: the anchor and its parts (empty: the anchor's row alone)
    std::optional<f32>                drop_max;  // on:"floor"/snap: rest on a surface this far below at most, else stay
    std::string                       align{"top-center"};   // top-center | edge:+X | edge:-X | edge:+Z | edge:-Z
    std::optional<Vec3>               facing;
    std::optional<f32>                yaw;
    Vec3                              offset{};
    f32                               grid_snap{};
    bool                              snap_surface{};
    bool                              keep_upright{true};
    bool                              avoid_overlap{};
    f32                               clearance{};
    std::optional<u16>                region;
    std::vector<u32>                  exclude;   // rows the placed object may touch (itself when moving one)
};

// Must-fail: with the viewport's triangles, no box overlap is ever confirmed (everything fits).
inline bool g_mutant_placement_misses_triangles = false;

// Resolves ids (handle, nodeid:0x..., exact label) to snapshot rows.
Result<u32> resolve_row(const SceneSnapshot&, const Json& id);
Result<Relation> parse_relation(const SceneSnapshot&, const Json&);
Result<PlacedPose> solve_placement(const SceneSnapshot&, const SpatialQueries&, const Relation&, const Footprint&);

Aabb footprint_box(Vec3 pivot, f32 yaw_deg, const Footprint&) noexcept;

struct PlacementCheck {
    bool                              fits{true};
    std::vector<std::pair<u32, f32>>  collisions;   // row, penetration in metres
    std::optional<std::pair<u32, f32>> support;     // row below and the gap to it
    std::optional<f32>                clearance_up;
};
PlacementCheck check_placement(const SpatialQueries&, Vec3 pivot, f32 yaw_deg, const Footprint&, std::span<const u32> exclude,
                               f32 clearance = 0.f);

// The surface below `p` (from 0.5 m above it), skipping `exclude`. With the viewport's triangles a piece whose box
// holds the ray's start (a room, an arena shell) still offers its floor, and a box whose triangles miss the ray is
// looked past.
std::optional<RayHit> surface_below(const SpatialQueries&, Vec3 p, std::span<const u32> exclude, f32 max = 200.f);

// Poisson-disc samples on a 0.5 m grid inside `region`, resting on what lies below, each fitting the footprint.
std::vector<Vec3> free_space(const SpatialQueries&, const Region&, const Footprint&, u32 n, f32 min_spacing, u32 seed);

// Moves that line rows up on one axis (mode -1 min, 0 centre, +1 max) or spread them evenly between the extremes.
// Each pose's `pos` is the row's new bounds bottom-centre; the move is pos minus the old bottom-centre.
std::vector<PlacedPose> align_rows(const SceneSnapshot&, std::span<const u32> rows, int axis, int mode);
std::vector<PlacedPose> distribute_rows(const SceneSnapshot&, std::span<const u32> rows, int axis);
Vec3 bottom_centre(const Aabb&) noexcept;

enum class SymmetryMode : u8 { Rotate180, Mirror };
enum Sym : u8 { kSymNone = 0, kSymX = 1, kSymZ = 2, kSymXZ = 3, kSymRadial = 4 };
struct SymmetryRecord { u8 sym; std::optional<std::string> twin; Trs twin_xf; };      // §11.5
inline bool g_mutant_symmetry_busy = false;   // must-fail: the old E_BUSY for an unmeasured model
using SymmetryLookup = std::function<const SymmetryRecord*(std::string_view model)>;  // null = not measured yet
struct SymmetricPose { PlacedPose pose; std::optional<std::string> twin_model; std::optional<std::string> warning; };
Result<std::vector<SymmetricPose>> symmetric_poses(const SceneSnapshot&, std::span<const PlacedPose>,
                                                   const TeamAxis&, SymmetryMode, const SymmetryLookup&, bool strict);

// The rigid map a symmetric pose applies to a world point of the original (rotate_180, or mirror's reflection).
Vec3 symmetric_point(const TeamAxis&, SymmetryMode, Vec3 p) noexcept;

}  // namespace echo::agent

#pragma once
// The `scene` and `space` read kinds of ec_read (MCP_DESIGN 6.3), as pure functions of a snapshot. A3's read-kind
// registry wraps them (ReadKindDef: scene and space run on workers; `against:"visual"` needs the main thread, so
// the caller passes a VisualRaycast only when it runs there).
#include <optional>
#include <string>

#include "agent/json_util.hpp"
#include "agent/placement.hpp"
#include "agent/scene_index.hpp"
#include "agent/spatial.hpp"

namespace echo::agent {

inline constexpr std::size_t kFindTokenCap = 8000;   // a find page is cut at a row boundary past this
inline constexpr u32         kMaxQueries = 64;
inline constexpr u32         kMaxRays = 4096;
inline constexpr u32         kMaxMapCells = 64;

// Tokens are estimated as bytes / 4 (JSON of short keys and numbers runs close to that).
inline std::size_t estimate_tokens(std::string_view json) noexcept { return (json.size() + 3) / 4; }

Result<std::string> read_scene(const SceneSnapshot&, const Json& args);
class CollisionIndex;
class DrawnGeometry;
// `collision` answers against:"collision" when given; `collision_building` says one is being built for the caller.
Result<std::string> read_space(const SceneSnapshot&, const Json& args, const VisualRaycast& visual = {},
                               const SymmetryLookup& symmetry = {}, const CollisionIndex* collision = nullptr,
                               bool collision_building = false, const DrawnGeometry* drawn = nullptr);

// The coordinate conventions block (MCP_DESIGN 11.1), derived from the camera and rotation code it describes.
Json conventions_json();

struct AsciiMapOptions {
    std::string                       plane{"XZ"};   // XZ top-down; XY or ZY elevations
    u32                               cells{48};
    std::optional<std::pair<f32, f32>> range;        // along the third axis
    bool                              legend{true};
};
Result<Json> ascii_map(const SceneSnapshot&, const Region&, const AsciiMapOptions&);

}  // namespace echo::agent

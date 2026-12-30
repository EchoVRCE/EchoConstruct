#pragma once
// Script location points (SCRIPTING_V3 6.1-6.3): the vector constants a script bakes into its DLL, as
// points the editor can draw, drag and tie to an actor. A point's three lanes are three Tier C
// constants; editing one writes model::ScriptConstEdit rows through script_const_edit.

#include <echo/document-model/document.hpp>
#include <echo/scripting/lift_facts.hpp>

#include <array>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace echo::script {

struct ScriptPoint {
    std::string        node;     // "node_<hex>"
    std::string        port;     // "targetpos", without the lane
    Vec3               value;    // as the stock DLL holds it
    std::array<u32, 3> bits{};   // x, y, z
    std::string        why_not;  // empty when every lane has an editable site
};

// One point per (node, vector port) whose .x, .y and .z lanes the lift recorded, in facts order.
// `facts` must have been through locate_const_sites on the same `dll`; a lane whose value cannot be
// read from the image drops its point.
std::vector<ScriptPoint> script_points(const LiftFacts& facts, std::span<const u8> dll);

// A point that names a place. Rotation, orientation and quaternion ports are lifted as vectors too (a
// quaternion also has a .w lane), but they are not locations and are edited in the script card instead.
bool is_location_point(const LiftFacts& facts, const ScriptPoint& point);

// The actor a point is tied to: the single candidate within `tolerance` metres. None, or two, is no tie;
// a tie is a measured coincidence, so an ambiguous one is not proven.
std::optional<std::size_t> tie_anchor(Vec3 point, std::span<const Vec3> candidates, f32 tolerance = 0.01f);

// The point carried rigidly with its anchor: after * before^-1 * p. Scale is not applied.
Vec3 follow_point(Vec3 point, const Trs& before, const Trs& after);

enum class PointEditMutant : u8 { None, EveryLane };   // EveryLane (tests): unchanged lanes are rewritten too

// The constant edits that move `point` to `next`, one per lane whose bits change. Refuses with the lane's
// SCR.PATCH.* diagnostic when a changed lane is not editable.
Result<std::vector<model::ScriptConstEdit>> script_point_edits(const LiftFacts& facts, u64 asset,
                                                               const ScriptPoint& point, Vec3 next,
                                                               PointEditMutant = PointEditMutant::None);

}  // namespace echo::script

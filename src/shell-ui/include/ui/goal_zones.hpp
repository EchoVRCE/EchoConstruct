#pragma once
// W3-GOALZONES: a goal's (CR15FlagBaseCR) eight volumes, where they score. The record stores each volume in world
// space at the pose the goal was baked at (frames.tsv); the export carries a used volume rigidly to where the goal
// stands now and leaves a zero-size one as stored (PlacementPoses). The card's handles and the mode.goal_zone_set op show
// and edit the volume where the export puts it, and write it back in the frame it is stored in. No ImGui.
#include <optional>
#include <string_view>

#include <echo/assembler/placement.hpp>
#include <echo_contracts.hpp>

namespace echo::ui {
class EditorController;

enum class GoalZoneShape : u8 { Box, Sphere };

struct GoalZoneSpec {
    std::string_view name;    // mode.goal_zone_set's `zone`: component_editability.tsv's field name
    std::string_view label;
    GoalZoneShape    shape;
    std::string_view centre, rotation, size;   // record fields; a sphere has no rotation and its size is the radius
};

inline constexpr GoalZoneSpec kGoalZones[] = {
    {"respawn_box", "Respawn box", GoalZoneShape::Box, "respawnbox.pos", "respawnbox.rot", "respawnbox.half"},
    {"goal_box", "Goal box", GoalZoneShape::Box, "goalbox.pos", "goalbox.rot", "goalbox.half"},
    {"respawn_sphere", "Respawn sphere", GoalZoneShape::Sphere, "respawnsphere.centre", {}, "respawnsphere.radius"},
    {"goal_sphere", "Goal sphere", GoalZoneShape::Sphere, "goalsphere.centre", {}, "goalsphere.radius"},
    {"shot_on_goal_sphere", "Shot on goal", GoalZoneShape::Sphere, "shotongoalsphere.centre", {}, "shotongoalsphere.radius"},
    {"score_zone_0", "Score zone 1", GoalZoneShape::Sphere, "scorezone0.centre", {}, "scorezone0.radius"},
    {"score_zone_1", "Score zone 2", GoalZoneShape::Sphere, "scorezone1.centre", {}, "scorezone1.radius"},
    {"score_zone_2", "Score zone 3", GoalZoneShape::Sphere, "scorezone2.centre", {}, "scorezone2.radius"},
};
inline constexpr f32 kGoalZoneMinShown = 0.25f;   // an unused (zero-size) volume's handle size, metres

const GoalZoneSpec* find_goal_zone(std::string_view name) noexcept;
CsNameHash          goal_zone_system() noexcept;

// One volume as its record fields hold it, or where it scores (world, the goal's current pose). `used`: non-zero
// size; a sphere's radius is half.x.
struct GoalZone {
    Vec3 centre{};
    Quat rotation{};
    Vec3 half{};
    bool used{};
};
std::optional<GoalZone> read_goal_zone(const model::ComponentInstance&, const GoalZoneSpec&);

// The open document's placement as the export derives it, rebuilt only when the controller opens or resets a
// document (its import poses change only then), never per frame.
const PlacementPoses& goal_zone_poses(const EditorController&);

// Where the export puts the stored volume. An unused one is shown just above the goal at kGoalZoneMinShown, to grab.
GoalZone goal_zone_world(const PlacementPoses&, const model::Actor&, const GoalZoneSpec&, const GoalZone& stored);
// The stored volume the export puts at `world`; a size of zero leaves the volume unused.
GoalZone goal_zone_stored(const PlacementPoses&, const model::Actor&, const GoalZoneSpec&, const GoalZone& world);
// `stored` as record writes for the goal's component: only the fields that change, kinds kept.
std::vector<std::pair<FieldId, model::FieldValue>> goal_zone_writes(const model::ComponentInstance&, const GoalZoneSpec&,
                                                                   const GoalZone& stored);

// goal_zones_tests --goal-mutant world-space: the stored volume is the world one, as if the record were not baked
// at the goal's reference pose. None in the product.
enum class GoalZoneMutant : u8 { None, WorldSpace };
void set_goal_zone_mutant(GoalZoneMutant) noexcept;

}  // namespace echo::ui

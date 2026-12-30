#pragma once

// Placement derivation: every copy of an actor's transform that a level file holds is
// rebuilt from Actor.transform at export. The component tables take theirs through
// `PlacementPoses::derive_record`; the scene and static-instance files through `emit_placement`.
//
// The Document's copies are the reference the derivation starts from (the pose and bounds baked at
// import, or copied with an added actor), not current values. A reader that needs an actor's
// current placement copies derives them here instead of reading the stored fields.

#include <unordered_map>
#include <utility>
#include <vector>

#include <echo/assembler/package.hpp>

namespace echo {

class PlacementPoses {
public:
    explicit PlacementPoses(const model::Document&);

    // CTransformCR init_* become the actor's transform. CLevelAABBCR and CBoundingSphereCR are
    // world-space bounds baked at the actor's import pose; they move rigidly with the actor, and
    // are left bit-for-bit alone while it has not moved. CR15FlagBaseCR's goal, score and respawn
    // volumes are world-space shapes baked the same way and move rigidly with their goal actor.
    // Records of other systems are untouched.
    void derive_record(CsNameHash system, const model::Actor&,
                       std::vector<std::pair<FieldId, model::FieldValue>>& fields) const;

    // The pose the actor's stored bounds were baked at: its import pose, or for an actor the level
    // did not ship (added or duplicated) the CTransformCR init pose its copied components carry.
    Trs reference_pose(const model::Actor&) const;

private:
    struct Fields {
        CsNameHash transform, aabb, sphere, flag_base;
        FieldId    init_rotation, init_position, init_scale;
        FieldId    box_lo, box_hi;
        FieldId    centre_x, centre_y, centre_z, radius;
        bool       resolved{false};
    };
    struct GoalBox {
        FieldId pos, rot, half;
    };
    struct GoalSphere {
        FieldId centre, radius;
    };
    struct GoalVolumes {
        GoalBox    boxes[2];     // respawnbox, goalbox
        GoalSphere spheres[6];   // respawnsphere, goalsphere, shotongoalsphere, scorezone0-2
        bool       resolved{false};
    };
    void derive_goal_volumes(const Trs& ref, const Trs& now,
                             std::vector<std::pair<FieldId, model::FieldValue>>& fields) const;

    Fields                           fields_{};
    GoalVolumes                      goal_{};
    std::unordered_map<u64, Trs>     import_poses_;
};

}  // namespace echo

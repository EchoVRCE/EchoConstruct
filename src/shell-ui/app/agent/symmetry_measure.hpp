#pragma once
// Mirror symmetry measured from the model data the viewport already holds: no table derived from game files is kept.

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "agent/placement.hpp"

namespace echo::render {
class LiveScene;
}

namespace echo::agent {

// symmetric_poses' model key for the mesh an actor draws.
std::string drawn_model_key(const std::string& handle);

// Which mirror planes through the actor's pivot (local x = 0, z = 0) carry its drawn vertices onto themselves, as Sym
// bits (kSymX, kSymZ, kSymXZ or kSymNone). Every placement is drawn at its actor's transform, so the mesh's own
// vertex space is the actor's frame. Nullopt when the scene draws nothing for the actor.
std::optional<u8> measured_symmetry(const render::LiveScene&, ActorId);

// must-fail: report every model as symmetric on both planes without comparing vertices.
inline bool g_mutant_symmetry_unmeasured = false;

// A lookup for drawn_model_key keys that measures each actor on first use; `records` keeps the answers.
SymmetryLookup measuring_lookup(const render::LiveScene&, const SceneSnapshot&, std::map<std::string, SymmetryRecord, std::less<>>& records);

// The symmetry a map's drawn objects have, measured from their world boxes alone: a half-turn about a vertical
// line, or a mirror across the plane x = centre_x or z = centre_z. The middle is where pairs of same-sized boxes
// say it is, never the origin or the goals' midpoint (on the stock arena the goals' midpoint is 3.6 cm off, which
// alone leaves nine objects in ten without a twin). A mirror across a slanted plane is not looked for.
enum class MapSymmetry : u8 { None, HalfTurn, MirrorX, MirrorZ };

// A twin is a box equal to the object's carried box, corner for corner. Measured on the stock arena: 99 in 100 twins
// sit within 4.4 cm, a few stock pieces are 5 to 21 cm out of place, and nothing lies between 21 and 42 cm.
inline constexpr f32 kTwinExactSlack = 0.05f;   // or 1% of the box's largest side
inline constexpr f32 kTwinNearSlack = 0.25f;
inline constexpr u32 kFewestJudged = 8;

struct SymmetryOverlay {
    struct Mark {
        ActorId            id{};
        Aabb               box{};
        std::optional<f32> off;   // its twin is this far out of place (5 to 25 cm); nullopt: it has no twin
    };
    // True when three in four drawn objects have a twin under `closest`. Stock, measured: the arena 97%; the lobby and
    // the three combat maps 56 to 62% under their closest symmetry, and they are reported as having none.
    bool              found{};
    MapSymmetry       closest{MapSymmetry::None};
    f32               centre_x{}, centre_z{};
    u32               judged{};   // drawn objects with a box
    u32               twins{};    // of those, the ones with a twin within kTwinExactSlack under `closest`
    std::vector<Mark> unmatched;  // when found: the judged objects that are not among `twins`, rows ascending
};
// `drawn`: whether the viewport draws a mesh for the object (draws_mesh).
SymmetryOverlay symmetry_overlay(const SceneSnapshot&, const std::function<bool(ActorId)>& drawn);

bool draws_mesh(const render::LiveScene&, ActorId);

// must-fail: every object is reported as having a twin.
inline bool g_mutant_twins_unmeasured = false;
// must-fail: the middle is taken 3.6 cm off, as the goals' midpoint is on the stock arena.
inline bool g_mutant_symmetry_centre_off = false;

}  // namespace echo::agent

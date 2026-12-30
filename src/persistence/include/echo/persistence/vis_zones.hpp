#pragma once
// VISZONES (VISZONES_DESIGN §6.4): the only writers of Document::vis_zones and Document::vis_rules. Each call is one
// journaled undo step holding the state before and after, and the snapshot's vis sections share its byte layout.
#include <echo/persistence/project.hpp>

#include <functional>
#include <optional>
#include <span>
#include <string>

namespace echo::persist {

using model::VisObjectRule;
using model::VisUserZone;
using model::VisZoneModel;

inline constexpr std::size_t kVisMaxUserZones = 256;
inline constexpr std::size_t kVisMaxSeesOverrides = 4096;
inline constexpr f32         kVisMinHalf = 0.05f;   // metres, per axis
inline constexpr f32         kVisMaxHalf = 5e4f;
inline constexpr u64         kVisUserIdMask = (1ull << 62) - 1;

// Returns a candidate user zone id; values outside 1 .. 2^62-1 or already in use are drawn again.
using VisIdSource = std::function<u64()>;   // empty: 62-bit random

// The model becomes `next`, normalized: rows sorted, a stock box bitwise equal to the carried box stored as nullopt,
// and a stock entry equal to the default dropped. Refused (Blocking VIS.MODEL.*): a Baked user zone, a non-finite or
// degenerate box, a half outside [0.05, 5e4] m, a duplicate id or volume, a stock volume the carried PVS lacks, a
// self or dangling sees override, more than 256 user zones or 4096 overrides.
Result<AuthoredCommand> author_set_vis_zones(const model::Document&, VisZoneModel next, std::string label);

// Adds `zone_without_id` under an id drawn from `ids`; the journal records the id, so replay never draws again.
Result<AuthoredCommand> author_add_vis_zone(const model::Document&, VisUserZone zone_without_id, std::string label,
                                            const VisIdSource& ids = {});

struct VisRuleChange {
    ActorNameHash                actor{};
    std::optional<VisObjectRule> next;   // nullopt = Auto
};
// One step for the whole span. Zones sets are sorted and made unique; refused: an empty Zones set, a zone the model
// lacks, an actor named twice, a rule whose actor differs from its change's.
Result<AuthoredCommand> author_set_vis_rules(const model::Document&, std::span<const VisRuleChange>, std::string label);

// One compound step: the zone goes (a stock zone is marked deleted), the overrides naming it go, and every tie drops
// it; a tie left with no zone becomes Always.
Result<AuthoredCommand> author_delete_vis_zone(const model::Document&, model::VisZoneId, std::string label);

// The boxes of the level's carried PVS volumes, in volume order; nullopt when the level carries no readable PVS.
// Decodes the resource on every call.
std::optional<std::vector<Obb>> vis_carried_volumes(const model::Document&);

// The first reason `model` is not a form Document::vis_zones may hold, or empty. Ignores the carried PVS.
std::string vis_zone_model_problem(const VisZoneModel& model);

}  // namespace echo::persist

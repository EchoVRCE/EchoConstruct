#include <echo/document-model/gameplay.hpp>

#include "tables.hpp"

namespace echo::model::gameplay::detail {

// A15: the goal is CR15FlagBaseCR, teamid 0 blue and 1 orange.
std::optional<Goal> read_goal(const Actor& actor) {
    const Table& t = flag_base_table();
    const ComponentInstance* comp = component(actor, t.system);
    if (comp == nullptr) return std::nullopt;
    static const FieldId kTeam = t.field("teamid");
    static const FieldId kPos = t.field("goalbox.pos");
    static const FieldId kRot = t.field("goalbox.rot");
    static const FieldId kHalf = t.field("goalbox.half");

    Goal goal;
    goal.actor = actor.id;
    const u32 team = u32_of(*comp, kTeam).value_or(kUnsetId);
    if (team == 0) goal.team = Team::Blue;
    if (team == 1) goal.team = Team::Orange;
    if (const FieldValue* v = field(*comp, kPos); v && std::holds_alternative<Vec3>(v->v)) goal.box.pos = std::get<Vec3>(v->v);
    if (const FieldValue* v = field(*comp, kRot); v && std::holds_alternative<Quat>(v->v)) goal.box.rot = std::get<Quat>(v->v);
    if (const FieldValue* v = field(*comp, kHalf); v && std::holds_alternative<Vec3>(v->v)) goal.box.half = std::get<Vec3>(v->v);
    return goal;
}

}  // namespace echo::model::gameplay::detail

#include <echo/document-model/gameplay.hpp>

#include <algorithm>

#include "tables.hpp"

namespace echo::model::gameplay {
namespace detail {
namespace {

Table resolve(std::string_view type_name) {
    Table t;
    t.layout = registry::cr_layout_for_type(registry::type_key_of_name(type_name));
    if (t.layout != nullptr) t.system = registry::system_key_of(*t.layout);
    return t;
}

}  // namespace

// A name the layout lacks is a programming error in this facade, caught by gameplay_tests; the
// sentinel id matches no stored field, so a read yields nothing rather than a wrong field.
FieldId Table::field(std::string_view name) const noexcept {
    if (layout != nullptr && layout->record != nullptr) {
        for (const registry::FieldSpec& f : layout->record->fields) {
            if (f.name == name) return f.id;
        }
    }
    return FieldId{~0u};
}

const Table& spawn_table() {
    static const Table t = resolve(registry::kSpawnPointType);
    return t;
}
const Table& flag_base_table() {
    static const Table t = resolve(registry::kFlagBaseType);
    return t;
}
const Table& flag_table() {
    static const Table t = resolve(registry::kFlagType);
    return t;
}
const Table& frisbee_table() {
    static const Table t = resolve(registry::kFrisbeeType);
    return t;
}
const Table& trigger_table() {
    static const Table t = resolve(registry::kTriggerType);
    return t;
}

const ComponentInstance* component(const Actor& actor, CsNameHash system) noexcept {
    for (const ComponentInstance& c : actor.components) {
        if (c.system == system) return &c;
    }
    return nullptr;
}

const FieldValue* field(const ComponentInstance& comp, FieldId id) noexcept {
    for (const auto& [fid, value] : comp.fields) {
        if (fid == id) return &value;
    }
    return nullptr;
}

std::optional<u32> u32_of(const ComponentInstance& comp, FieldId id) noexcept {
    const FieldValue* value = field(comp, id);
    const u32*        v = value != nullptr ? std::get_if<u32>(&value->v) : nullptr;
    return v != nullptr ? std::optional<u32>(*v) : std::nullopt;
}

void set_u32(ComponentInstance& comp, FieldId id, u32 value) {
    FieldValue next;
    next.kind = registry::ValueKind::U32;
    next.v = value;
    auto at = std::lower_bound(comp.fields.begin(), comp.fields.end(), id,
                               [](const auto& f, FieldId want) { return f.first < want; });
    if (at != comp.fields.end() && at->first == id) {
        at->second = std::move(next);
    } else {
        comp.fields.insert(at, {id, std::move(next)});
    }
}

}  // namespace detail

std::size_t Gameplay::count(Team team) const noexcept {
    return static_cast<std::size_t>(std::count_if(spawns.begin(), spawns.end(), [team](const Spawn& s) {
        return s.kind == SpawnKind::Team && s.team == team;
    }));
}

std::size_t Gameplay::count(SpawnKind kind) const noexcept {
    return static_cast<std::size_t>(
        std::count_if(spawns.begin(), spawns.end(), [kind](const Spawn& s) { return s.kind == kind; }));
}

Gameplay read_gameplay(const Document& doc) {
    const CsNameHash spawn_system = detail::spawn_table().system;
    const CsNameHash trigger_system = detail::trigger_table().system;
    Gameplay out;
    for (const Actor& actor : doc.actors) {
        if (const ComponentInstance* spawn = detail::component(actor, spawn_system)) {
            out.spawns.push_back(detail::read_spawn(actor, *spawn));
        }
        if (std::optional<Goal> goal = detail::read_goal(actor)) out.goals.push_back(*goal);
        if (detail::is_disc(actor)) out.discs.push_back({actor.id});
        if (detail::component(actor, trigger_system) != nullptr) ++out.trigger_bindings;
    }
    return out;
}

std::vector<std::string> missing_for(Mode mode, const Gameplay& gp) {
    std::vector<std::string> missing;
    const auto has_goal = [&gp](Team team) {
        return std::any_of(gp.goals.begin(), gp.goals.end(), [team](const Goal& g) { return g.team == team; });
    };
    if (gp.spawns.empty()) missing.emplace_back("Add spawn points: players have nowhere to appear.");
    switch (mode) {
        case Mode::Arena:
            if (!has_goal(Team::Blue)) missing.emplace_back("Add a blue goal (copy one from a stock arena).");
            if (!has_goal(Team::Orange)) missing.emplace_back("Add an orange goal (copy one from a stock arena).");
            if (gp.discs.empty()) missing.emplace_back("Add the disc (copy it from a stock arena).");
            break;
        case Mode::Combat:   // the combat checklist is the validator's VAL.MODE rows (Issues panel)
        case Mode::Social:
            break;
    }
    return missing;
}

}  // namespace echo::model::gameplay

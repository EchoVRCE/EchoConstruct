#include <echo/document-model/gameplay.hpp>

#include <unordered_set>

#include "tables.hpp"

namespace echo::model::gameplay {
namespace {

// arena_a's two ids outside the law; A16 keeps them as they are until their meaning is decoded.
constexpr u32 kProtectedBlue = 10000;
constexpr u32 kProtectedOrange = 10100;

constexpr Team kTeamSeries[] = {Team::Blue, Team::Orange, Team::Spectator, Team::Social};

std::vector<Diagnostic> refusal(std::string code, std::string message) {
    return {{Severity::Blocking, std::move(code), std::move(message), {}, {}}};
}

}  // namespace

std::string_view team_name(Team team) noexcept {
    switch (team) {
        case Team::Blue: return "Blue";
        case Team::Orange: return "Orange";
        case Team::Spectator: return "Spectator";
        case Team::Social: return "Social";
        case Team::Other: break;
    }
    return "Other";
}

u32 spawn_id(Team team, u32 slot) noexcept { return slot + kTeamStride * static_cast<u32>(team); }

namespace detail {

Spawn read_spawn(const Actor& actor, const ComponentInstance& comp) {
    const Table& t = spawn_table();
    static const FieldId kId = t.field("id");
    static const FieldId kFlags = t.field("component_flags");
    Spawn s;
    s.actor = actor.id;
    s.id = u32_of(comp, kId).value_or(kUnsetId);
    if (is_primary_spawn(s.id, u32_of(comp, kFlags).value_or(0))) {
        s.kind = SpawnKind::Primary;
    } else if (s.id == kProtectedBlue || s.id == kProtectedOrange) {
        s.kind = SpawnKind::Protected;
        s.team = s.id == kProtectedBlue ? Team::Blue : Team::Orange;
    } else if (s.id < kTeamStride * std::size(kTeamSeries) && s.id % kTeamStride < kSlotsPerTeam) {
        s.kind = SpawnKind::Team;
        s.team = kTeamSeries[s.id / kTeamStride];
        s.slot = s.id % kTeamStride;
    }
    return s;
}

}  // namespace detail

std::string spawn_label(const Spawn& s, Mode mode) {
    const std::string team = s.team == Team::Spectator && mode == Mode::Combat ? "Shared" : std::string(team_name(s.team));
    switch (s.kind) {
        case SpawnKind::Team: return team + " Spawn " + std::to_string(s.slot);
        case SpawnKind::Primary: return "Primary Spawn";
        case SpawnKind::Protected: return team + " Spawn (id " + std::to_string(s.id) + ")";
        case SpawnKind::Other: break;
    }
    return "Spawn (id " + std::to_string(s.id) + ")";
}

namespace {

std::optional<u32> free_slot(const std::unordered_set<u32>& used, Team team) {
    if (team == Team::Other) return std::nullopt;
    for (u32 slot = 0; slot < kSlotsPerTeam; ++slot) {
        if (!used.contains(spawn_id(team, slot))) return slot;
    }
    return std::nullopt;
}

}  // namespace

std::optional<u32> next_free_slot(const Gameplay& gp, Team team) {
    std::unordered_set<u32> used;
    for (const Spawn& s : gp.spawns) used.insert(s.id);
    return free_slot(used, team);
}

std::unordered_set<u32> spawn_ids(const Document& doc) {
    std::unordered_set<u32> used;
    for (const Spawn& s : read_gameplay(doc).spawns) {
        used.insert(s.id);
        if (s.kind == SpawnKind::Primary) used.insert(kUnsetId);   // a flagged primary holds the primary's place too
    }
    return used;
}

void renumber_copied_spawn(std::vector<ComponentInstance>& components, std::unordered_set<u32>& used) {
    const detail::Table& t = detail::spawn_table();
    for (const ComponentInstance& comp : components) {
        if (comp.system != t.system) continue;
        const Spawn copied = detail::read_spawn(Actor{}, comp);
        // The level's only primary (Add spawn points refilling a map that lost it) stays one.
        if (copied.kind == SpawnKind::Primary && used.insert(kUnsetId).second) {
            (void)stamp_spawn(components, kUnsetId);
            return;
        }
        const Team team = copied.kind == SpawnKind::Primary ? Team::Blue : copied.team;
        const std::optional<u32> slot = free_slot(used, team);
        if (!slot) return;
        const u32 id = spawn_id(team, *slot);
        (void)stamp_spawn(components, id);
        used.insert(id);
        return;
    }
}

Result<SpawnPlan> plan_spawn(const Document& doc, Team team) { return plan_spawn(doc, team, doc); }

Result<SpawnPlan> plan_spawn(const Document& doc, Team team, const Document& prototypes) {
    const Gameplay gp = read_gameplay(doc);
    const std::optional<u32> slot = next_free_slot(gp, team);
    if (!slot) {
        const std::string why = team == Team::Other
                                    ? "Spawn points are added for a team: Blue, Orange, Spectator or Social."
                                    : "All " + std::to_string(kSlotsPerTeam) + " " + std::string(team_name(team))
                                          + " spawn slots are taken; the game reads no more than that per team. Delete a "
                                          + std::string(team_name(team)) + " spawn point, or move one to another team, first.";
        return refusal("GAMEPLAY.SPAWN.FULL", why);
    }
    // Prefer a copy of the same team's spawn, then any team spawn: both carry ordinary flags.
    const Gameplay source = &prototypes == &doc ? Gameplay{} : read_gameplay(prototypes);
    const std::vector<Spawn>& spawns = &prototypes == &doc ? gp.spawns : source.spawns;
    const Spawn* prototype = nullptr;
    for (const Spawn& s : spawns) {
        if (s.kind != SpawnKind::Team) continue;
        if (s.team == team) {
            prototype = &s;
            break;
        }
        if (prototype == nullptr) prototype = &s;
    }
    if (prototype == nullptr && !spawns.empty()) prototype = &spawns.front();
    if (prototype == nullptr) {
        return refusal("GAMEPLAY.SPAWN.NO_PROTOTYPE",
                       "This level has no spawn point to copy yet. Copy one from one of the game's levels (Ctrl+C) "
                       "and paste it here; after that, Add Spawn Point numbers new ones for you.");
    }
    return SpawnPlan{prototype->actor, team, *slot, spawn_id(team, *slot)};
}

Status stamp_spawn(std::vector<ComponentInstance>& components, u32 id) {
    const detail::Table& t = detail::spawn_table();
    static const FieldId kId = t.field("id");
    static const FieldId kFlags = t.field("component_flags");
    for (ComponentInstance& comp : components) {
        if (comp.system != t.system) continue;
        detail::set_u32(comp, kId, id);
        if (const std::optional<u32> flags = detail::u32_of(comp, kFlags)) {
            detail::set_u32(comp, kFlags, *flags & ~kPrimaryFlag);
        }
        return {};
    }
    return Status(refusal("GAMEPLAY.SPAWN.NOT_A_SPAWN", "The copied object is not a spawn point, so it cannot be placed as one. Copy a spawn point instead."));
}

}  // namespace echo::model::gameplay

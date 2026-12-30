#include <echo/document-model/gameplay_hosts.hpp>

#include "tables.hpp"
#include <echo/spec-registry/actor_refs.hpp>

#include <echo/spec-registry/registry.hpp>

#include <array>
#include <vector>

namespace echo::model {
namespace {

constexpr u64 kUnset = 0xFFFFFFFFFFFFFFFFull;
constexpr u32 kUnsetU16 = 0xFFFF;
constexpr u32 kSpawnPrimaryBit = 0x10;   // SR15SpawnPointCD component_flags "Primary"

CsNameHash system_of(std::string_view type_name) {
    return static_cast<CsNameHash>(static_cast<u64>(rad_hash(type_name)));
}

// Resolved once: the layouts are static, so a ref that resolves at start-up resolves forever.
FieldRef resolve(std::string_view type_name, std::string_view field_name) {
    Result<FieldRef> ref = FieldAccess::resolve(system_of(type_name), field_name);
    return ref.has_value() ? ref.value() : FieldRef{};
}

std::optional<u32> u32_field(const ComponentInstance& comp, FieldRef ref) {
    const FieldValue* value = FieldAccess::read(comp, ref);
    if (value == nullptr) return std::nullopt;
    const u32* v = std::get_if<u32>(&value->v);
    return v != nullptr ? std::optional<u32>(*v) : std::nullopt;
}

// Team numbering is the spawn-id law's: id = slot + 100 * team (BUILD_AND_PLAY.md s4).
std::string team_label(u32 team) {
    switch (team) {
        case 0: return "blue team";
        case 1: return "orange team";
        case 2: return "spectators";
        case 3: return "social";
        default: return "team " + std::to_string(team);
    }
}

std::optional<GameplayHost> role_of(const ComponentInstance& comp) {
    static const CsNameHash kGoal = system_of(registry::kFlagBaseType);
    static const CsNameHash kDiscFlag = system_of(registry::kFlagType);
    static const CsNameHash kDisc = system_of(registry::kFrisbeeType);
    static const CsNameHash kTrigger = system_of(registry::kTriggerType);
    static const CsNameHash kSpawn = system_of(registry::kSpawnPointType);
    static const FieldRef kGoalTeam = resolve(registry::kFlagBaseType, "teamid");
    static const FieldRef kSpawnId = resolve(registry::kSpawnPointType, "id");
    static const FieldRef kSpawnFlags = resolve(registry::kSpawnPointType, "component_flags");

    if (comp.system == kGoal) {
        const std::optional<u32> team = u32_field(comp, kGoalTeam);
        return GameplayHost{GameplayRole::Goal, true,
                            team && *team != kUnsetU16 ? "the " + team_label(*team) + " goal"
                                                     : std::string("a goal")};
    }
    if (comp.system == kDisc || comp.system == kDiscFlag) {
        return GameplayHost{GameplayRole::Disc, true, "the disc"};
    }
    if (comp.system == kTrigger) {
        return GameplayHost{GameplayRole::InputTrigger, true, "the controller-trigger binding"};
    }
    if (comp.system == kSpawn) {
        const std::optional<u32> id = u32_field(comp, kSpawnId);
        const bool primary = (u32_field(comp, kSpawnFlags).value_or(0) & kSpawnPrimaryBit) != 0;
        std::string reason = primary ? "the primary spawn point" : "a spawn point";
        if (id && *id != kUnsetU16) reason += " (id " + std::to_string(*id) + ")";
        // Without a Primary, a player whose spawn id is missing has nowhere to spawn.
        return GameplayHost{GameplayRole::SpawnPoint, primary, std::move(reason)};
    }
    return std::nullopt;
}

bool more_binding(const GameplayHost& a, const GameplayHost& b) {
    if (a.required != b.required) return a.required;
    return static_cast<u8>(a.role) < static_cast<u8>(b.role);
}

}  // namespace

std::optional<GameplayHost> is_gameplay_host(const Actor& actor) {
    static const std::array<u64, 3> kLookedUpNames = {
        static_cast<u64>(rad_hash("blue_goal")),
        static_cast<u64>(rad_hash("orange_goal")),
        static_cast<u64>(rad_hash("game_frisbee")),
    };
    const u64 name_hash = actor.name.empty() ? 0 : static_cast<u64>(rad_hash(actor.name));
    for (u64 looked_up : kLookedUpNames) {
        if (static_cast<u64>(actor.nodeid) == looked_up || name_hash == looked_up) {
            return GameplayHost{GameplayRole::NamedObjective, true,
                                "an objective the arena finds by name"};
        }
    }
    std::optional<GameplayHost> best;
    for (const ComponentInstance& comp : actor.components) {
        std::optional<GameplayHost> role = role_of(comp);
        if (role && (!best || more_binding(*role, *best))) best = std::move(role);
    }
    return best;
}

std::optional<std::string> gameplay_identity(const Actor& actor) {
    static const CsNameHash kGoal = system_of(registry::kFlagBaseType);
    static const FieldRef kGoalTeam = resolve(registry::kFlagBaseType, "teamid");
    for (const ComponentInstance& comp : actor.components) {
        if (comp.system == kGoal) {
            const std::optional<u32> team = u32_field(comp, kGoalTeam);
            if (team && *team != kUnsetU16) return "the " + team_label(*team) + " goal";
        }
    }
    if (gameplay::detail::is_disc(actor)) return std::string("the disc");
    return std::nullopt;
}

namespace {

struct RefField {
    CsNameHash       system;
    std::string_view field;
    FieldRef         ref;
};

const std::vector<RefField>& ref_fields() {
    static const std::vector<RefField> fields = [] {
        const auto make = [](std::string_view type_name, std::string_view field_name) {
            return RefField{system_of(type_name), field_name, resolve(type_name, field_name)};
        };
        std::vector<RefField> out{make(registry::kFlagType, "homebaseactor.nodeid"),
                                  make(registry::kTriggerType, "lefttriggeractor.nodeid"),
                                  make(registry::kTriggerType, "righttriggeractor.nodeid")};
        // Typed actor references declared beside their layouts (FS_SEAMS1.md §7).
        for (const registry::ActorRefDecl& decl : registry::actor_reference_decls()) {
            out.push_back(make(decl.type_name, decl.field_name));
        }
        return out;
    }();
    return fields;
}

}  // namespace

bool is_actor_reference_field(const ComponentInstance& comp, const FieldValue& value) {
    for (const RefField& ref : ref_fields()) {
        if (comp.system == ref.system && FieldAccess::read(comp, ref.ref) == &value) return true;
    }
    return false;
}

void gameplay_references(const Actor& actor, std::vector<GameplayReference>& out) {
    for (const ComponentInstance& comp : actor.components) {
        for (const RefField& ref : ref_fields()) {
            if (comp.system != ref.system) continue;
            const FieldValue* value = FieldAccess::read(comp, ref.ref);
            const Symbol64* sym = value != nullptr ? std::get_if<Symbol64>(&value->v) : nullptr;
            if (sym == nullptr) continue;
            const u64 target = static_cast<u64>(*sym);
            if (target == kUnset || target == 0) continue;
            out.push_back({actor.nodeid, comp.system, ref.field, static_cast<ActorNameHash>(target)});
        }
    }
}

std::vector<GameplayReference> gameplay_references(const Document& doc) {
    std::vector<GameplayReference> out;
    for (const Actor& actor : doc.actors) gameplay_references(actor, out);
    return out;
}

}  // namespace echo::model

#include <ui/controller.hpp>
#include <ui/game_rules.hpp>

#include <algorithm>
#include <tuple>
#include <unordered_set>

#include <echo/codecs/emitters.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/document-model/validate.hpp>
#include <echo/spec-registry/registry.hpp>
#include <ui/gamemode_view.hpp>
#include <ui/inspect_setup.hpp>

namespace echo::ui {
namespace {

std::string_view range_team(u32 first) {
    switch (first / model::gameplay::kTeamStride) {
        case 0: return "Blue";
        case 1: return "Orange";
        case 2: return "Spectator";
        default: return "Social";
    }
}

bool g_primary_refuses = false;

}  // namespace

void plant_primary_refuses_for_test(bool on) noexcept { g_primary_refuses = on; }

Status default_primary_spawn(EditorController& c) {
    namespace gp = model::gameplay;
    if (!c.session().is_open() || c.play_preset().mode != gp::Mode::Arena) return {};
    const std::vector<gp::Spawn> spawns = gp::read_gameplay(c.document()).spawns;
    if (spawns.empty() || std::ranges::any_of(spawns, [](const gp::Spawn& s) { return s.kind == gp::SpawnKind::Primary; })) return {};
    if (g_primary_refuses) {
        return Status(std::vector{Diagnostic{Severity::Blocking, "VAL.SPAWN.PRIMARY", "This arena map has no main spawn point. Make one of its spawn points the main one.", {}, {}}});
    }

    const auto rank = [](const gp::Spawn& s) { return std::tuple(s.team != gp::Team::Blue, s.kind != gp::SpawnKind::Team, s.id, s.actor); };
    const gp::Spawn& chosen = *std::ranges::min_element(spawns, {}, rank);
    const CsNameHash spawn_system = codecs::system_of_type(registry::kSpawnPointType);
    const model::Actor* placed = model::find_actor(c.document(), chosen.actor);
    if (placed == nullptr) return {};
    const auto comp = std::ranges::find(placed->components, spawn_system, &model::ComponentInstance::system);
    if (comp == placed->components.end()) return {};
    const auto field_of = [&](std::string_view name) -> const model::FieldValue* {
        const std::optional<FieldId> id = inspect::field_id(spawn_system, name);
        if (!id) return nullptr;
        const auto at = std::ranges::find(comp->fields, *id, [](const auto& f) { return f.first; });
        return at == comp->fields.end() ? nullptr : &at->second;
    };
    const int index = static_cast<int>(comp - placed->components.begin());
    FieldWrite write{};
    if (const model::FieldValue* flags = field_of("component_flags"); flags != nullptr && std::holds_alternative<u32>(flags->v)) {
        model::FieldValue value = *flags;
        value.v = std::get<u32>(flags->v) | gp::kPrimaryFlag;
        write = {chosen.actor, index, *inspect::field_id(spawn_system, "component_flags"), std::move(value)};
    } else if (const model::FieldValue* id = field_of("id"); id != nullptr) {
        model::FieldValue value = *id;
        value.v = gp::kUnsetId;
        write = {chosen.actor, index, *inspect::field_id(spawn_system, "id"), std::move(value)};
    } else {
        return Status(std::vector{Diagnostic{Severity::Blocking, "UI.SPAWN_IDS.NO_FIELD", "A spawn point carries neither a flags field nor an id field.", {}, {}}});
    }
    const std::string name = gp::spawn_label(chosen, gp::Mode::Arena);
    Status made = c.commit_component_fields(std::span(&write, 1), "Make " + name + " the primary spawn");
    if (!made.ok()) return made;
    made.add({Severity::Info, "VAL.SPAWN.PRIMARY_DEFAULTED",
              "This arena map had no main spawn point, so " + name + " is now the main one. Undo takes it back.",
              name, {}});
    return made;
}

Status EditorController::give_free_spawn_ids(std::span<const ActorId> actors) {
    const CsNameHash spawn_system = codecs::system_of_type(registry::kSpawnPointType);
    const std::optional<FieldId> id_field = inspect::field_id(spawn_system, "id");
    if (!id_field) return refuse("UI.SPAWN_IDS.NO_FIELD", "The spawn point's id field is not in the registry.");

    std::vector<ActorId> ordered(actors.begin(), actors.end());
    std::ranges::sort(ordered);
    ordered.erase(std::unique(ordered.begin(), ordered.end()), ordered.end());

    const std::vector<model::gameplay::Spawn> spawns = model::gameplay::read_gameplay(document()).spawns;
    const auto spawn_of = [&spawns](ActorId actor) -> const model::gameplay::Spawn* {
        const auto it = std::ranges::find(spawns, actor, &model::gameplay::Spawn::actor);
        return it == spawns.end() ? nullptr : &*it;
    };
    const model::gameplay::Spawn* keeper = ordered.empty() ? nullptr : spawn_of(ordered.front());
    if (keeper == nullptr) return refuse("UI.SPAWN_IDS.GONE", "That spawn point is no longer in the level.");
    const u32 shared = keeper->id;
    std::optional<u32> first =
        detail::g_spawn_ids_mutant == detail::SpawnIdsMutant::DefaultBlue ? std::optional<u32>(0) : model::spawn_range_start(shared);
    // An id in no team's range (VAL.SPAWN.BAD_ID): every spawn point holding it, the first one too, moves to a free id.
    const bool rehome = !first;
    if (rehome) first = gamemode::rehome_range_start(spawns);

    std::unordered_set<u32> used = model::gameplay::spawn_ids(document());
    u32 next = *first;
    std::vector<FieldWrite> writes;
    for (ActorId actor : std::span(ordered).subspan(rehome ? 0 : 1)) {
        const model::gameplay::Spawn* spawn = spawn_of(actor);
        if (spawn == nullptr || spawn->id != shared) continue;   // no longer a duplicate of the kept one
        while (next < *first + model::gameplay::kSlotsPerTeam && used.contains(next)) ++next;
        if (next == *first + model::gameplay::kSlotsPerTeam) {
            return refuse("UI.SPAWN_IDS.FULL", std::string(range_team(*first)) + " team already uses every spawn id ("
                                                   + std::to_string(model::gameplay::kSlotsPerTeam) + "), so a repeated id has none left to "
                                                   "take. Delete a spawn point of that team, or move one to the other team.");
        }
        used.insert(next);
        const model::Actor& placed = *session_.commands().editor().actor(actor);
        const auto comp = std::ranges::find(placed.components, spawn_system, &model::ComponentInstance::system);
        if (comp == placed.components.end()) return refuse("UI.SPAWN_IDS.NO_FIELD", "A spawn point carries no id field.");
        const auto field = std::ranges::find(comp->fields, *id_field, [](const auto& f) { return f.first; });
        if (field == comp->fields.end()) return refuse("UI.SPAWN_IDS.NO_FIELD", "A spawn point carries no id field.");
        model::FieldValue value = field->second;
        value.v = next;
        writes.push_back({actor, static_cast<int>(comp - placed.components.begin()), *id_field, std::move(value)});
    }
    if (writes.empty()) return {};
    if (detail::g_spawn_ids_mutant == detail::SpawnIdsMutant::TwoGroups) {
        for (const FieldWrite& write : writes) {
            if (Status done = commit_component_fields(std::span(&write, 1), "Give free spawn ids"); !done.ok()) return done;
        }
        return {};
    }
    return commit_component_fields(writes, "Give free spawn ids");
}

}  // namespace echo::ui

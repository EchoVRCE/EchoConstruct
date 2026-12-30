#pragma once

// The journal factories for the structural edit commands. Private to persistence: edit_ops.cpp
// plans an edit, these build the live command and its journal entry from the same arguments.

#include <optional>
#include <span>
#include <string>
#include <vector>

#include <echo/document-model/commands.hpp>
#include <echo/persistence/project.hpp>

namespace echo::persist {

AuthoredCommand make_actor_set(model::ActorSetCommand::Direction,
                               std::vector<model::ActorImage>, model::SlotKeys,
                               std::vector<model::FieldPatch>, std::vector<model::BodyPatch>,
                               std::string label);

// A parent change as the journal stores it: ids for the live command, nodeids for a reload.
struct ParentRow {
    ActorId                      actor{};
    ActorNameHash                nodeid{};
    std::optional<ActorId>       before;
    std::optional<ActorNameHash> before_nodeid;
    std::optional<ActorId>       after;
    std::optional<ActorNameHash> after_nodeid;
};
AuthoredCommand make_reparent(std::vector<ParentRow>);

AuthoredCommand make_compound(std::vector<AuthoredCommand>, std::string label);

// One actor set as the journal recorded it: each actor's nodeid and the actor-table slot its image states.
struct ActorSetEvent {
    bool                                            insert{};
    std::vector<std::pair<u64, std::optional<u32>>> actors;
};
// The journal's actor sets in the order they were applied, compounds flattened; nullopt when one of them
// does not parse.
std::optional<std::vector<ActorSetEvent>> actor_set_events(std::span<const JournaledCommand> journal);

}  // namespace echo::persist

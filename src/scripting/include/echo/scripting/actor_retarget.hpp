#pragma once
// The absent-actor retarget (FROMSCRATCH_PLAN §10.5, D26, Rev 2.3.1 audit F4; K4
// builds it in src/scripting/actor_retarget.cpp).
//
// ORDER: K3's export wiring in map_builder.cpp calls it AFTER the kit alias remap. "Absent" means "not held
// by the export after aliasing", so a ref to a re-minted kit member has already become the minted id and
// is never nulled; a ref to a dropped or deleted actor (69503a23's capture volume, a donor-level name the
// target's import pose map lacks) goes to the null actor 0xFFFFFFFFFFFFFFFF, which is what 493 stock
// actordata rows name and what CScriptInstance::RefreshActors resolves an unknown actor to.
#include <cstddef>
#include <span>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::script {

struct RetargetedRef {
    u64         script{};                 // the script asset whose actordata row changed
    u64         actor{};                  // the absent actor it named
    std::size_t rows{};                   // rows changed for this (script, actor)
};

// Points every carried script actordata row that names an actor in `absent` at the null actor, whether or
// not the target's import pose map holds the name. `absent`: sorted ascending (unsigned), unique, and holding
// no nodeid the Document holds (that refuses SCR.RETARGET.HELD naming it). Returns one entry per
// (script, actor) changed, for the caller's Info lines. An empty `absent` changes nothing and returns empty.
Result<std::vector<RetargetedRef>> retarget_absent_actor_refs(model::Document&, std::span<const u64> absent);

}  // namespace echo::script

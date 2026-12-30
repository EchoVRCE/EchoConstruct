#pragma once
// Placing a stock particle effect (PARTICLES P5): the fresh CParticleEffectCR row a palette drop, the agent's create
// form and EditorController::add_particle_effect all write.
#include <echo/document-model/document.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/importers/effect_catalog.hpp>

namespace echo::ui {

// The row for stock effect `effect` at `offset` from its object: assetname = effect, scale 1, rot 0, no effectparams,
// and the effect's donor row (or the catalog's fallback donor for its draw kind) for every field placement does not
// set: pooling, lookup and component flags, attach type and behaviour. Refuses an effect the catalog does not list.
Result<model::ComponentInstance> particle_effect_component(const importers::EffectCatalog&, u64 effect, Vec3 offset = {});

// Must-fail lever for particle_place_tests: the fresh row's numpooled written as 0 instead of the donor's.
inline bool g_mutant_place_numpooled_zero = false;
// Must-fail lever: EditorController::add_event_volume keeps the new object when its component is refused.
inline bool g_mutant_place_no_rollback = false;
// Must-fail lever: the fresh row's assetname written as 0, so nothing names the effect to the package closure.
inline bool g_mutant_place_assetname_zero = false;

}  // namespace echo::ui

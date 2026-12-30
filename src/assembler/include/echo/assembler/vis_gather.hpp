#pragma once
// VISZONES 5.5a gather (VZ3a): the edit facts become the remap, every category 0/4/6 row becomes a BuildObject
// with its origin, and the reachable box is collected. emit_pvs (VZ3b) and the preview (VZ5c) feed the result
// to visbuild::plan_visibility.
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <unordered_set>
#include <vector>

#include <echo/assembler/stock_files.hpp>
#include <echo/assembler/vis_walls.hpp>
#include <echo/assembler/visibility_policy.hpp>
#include <echo/codecs/visibility_resource.hpp>
#include <echo_contracts.hpp>
#include <echo/visbuild/vis_build.hpp>

namespace echo::model { struct Actor; struct ComponentInstance; }

namespace echo {

struct VisRemap {
    codecs::VisibilityRemap      remap;          // instance/light/volume sources, vacated stock rows, open_every_cell
    bool                         foreign_world{};
    std::unordered_set<u64>      named_actors;   // nodeids a non-added fact names: never Baked
    std::unordered_set<u64>      added_actors;
};
// The remap producer. `carried` is the level's own PVS; the facts are visibility_edits' (or a subset of them).
VisRemap vis_remap(const model::Document&, std::span<const VisEditFact>, const codecs::VisibilityResource& carried);

// World bounds of what an actor draws, or nullopt when unknown. Without a source, an actor's bounds are centred
// on its position and span the whole reachable box, so it is located in every zone (over-drawn, never culled).
using ActorBounds = std::function<std::optional<Obb>(const model::Actor&)>;

// What each actor's model rows draw: the rows' AABBs under the actor's transform, plus a margin. Document meshes
// are read from the Document, stock models from `files` (null: stock models are unknown). Nullopt, so located
// everywhere, for an actor that moves (or hangs off one that does), a row posed by another transform, and a row
// whose model cannot be read. The Document must outlive the result.
ActorBounds vis_actor_bounds(const model::Document&, const StockFileFetch* files);

// The inputs reference `doc` (zones, rules) and `carried`; both must outlive them. `carried` null is a level with
// no PVS of its own (VZ9): every row is Added, so the zones and rules alone decide. Culling is automatic when the
// Document asks for it and `scenery` (null: not read) holds a wall.
Result<visbuild::BuildInputs> gather_build_inputs(const model::Document&, const codecs::VisibilityResource* carried,
                                                  const codecs::ExportedCounts&, const ActorBounds& = {}, const VisScenery* scenery = nullptr);
// The same, from facts the caller already holds (emit_pvs filters them by its must-fail levers).
Result<visbuild::BuildInputs> gather_build_inputs(const model::Document&, const codecs::VisibilityResource* carried,
                                                  const codecs::ExportedCounts&, std::span<const VisEditFact>,
                                                  const ActorBounds& = {}, const VisScenery* scenery = nullptr);

// The rows this export writes per category (the engine reads bit `offset + row` unbounded, E9).
Result<codecs::ExportedCounts> vis_exported_counts(const model::Document&);
// The level's own PVS decoded from its opaque body; nullopt when absent or unreadable.
std::optional<codecs::VisibilityResource> vis_carried_pvs(const model::Document&);

// The preview's overload: the carried PVS and the exported counts come from the Document itself.
struct GatheredInputs {
    std::shared_ptr<const codecs::VisibilityResource> carried;   // `inputs.stock` points here; null for a blank map
    visbuild::BuildInputs                             inputs;
};
// `files` as visibility_edits takes them.
Result<GatheredInputs> gather_build_inputs(const model::Document&, const ActorBounds& = {}, const VisScenery* scenery = nullptr,
                                           const StockFileFetch* files = nullptr);

// True when a zone was drawn, edited or given a sees choice. Automatic culling alone is no edit: an otherwise
// untouched stock level still ships its own visibility bytes.
bool vis_zones_edited(const model::VisZoneModel&);

// True when an actor moves or animates at run time (VISZONES 5.5 dynamic predicate).
bool vis_dynamic_actor(const model::Actor&);
// The object's one transform component; null when it has none, or several.
const model::ComponentInstance* vis_only_transform(const model::Actor&);

// Must-fail levers (VISZONES 7.3 `<input>_not_vacated`): facts of these inputs vacate nothing.
struct GatherFaults {
    std::vector<VisibilityInput> not_vacated;
};
void set_gather_faults(const GatherFaults&);

}  // namespace echo

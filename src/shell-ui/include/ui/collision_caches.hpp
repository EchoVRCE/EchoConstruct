#pragma once
// What the export ships for the level's collision, as the editor reads it: through the process caches (OWNERFIX6 3.2).
// The export and the scratch oracle call read_shipped_collision, which takes no caches.
#include <echo/assembler/collision_stage.hpp>
#include <ui/controller.hpp>

namespace echo::ui {

ShippedCollision read_shipped_collision_cached(const EditorController::ShippedCollisionInput&);

}  // namespace echo::ui

// OWNERFIX6 must-fail switches, read through perf::mutant (design 5.2); each packet adds its own read.
//   of6-wait-requested-key      F1   the worker waits for a ticket of the current key and posts no further poll
//   of6-poll-blocks             F1   poll_current waits on the running job
//   of6-worker-shares-adapter   F2   the worker path lists through a member listing
//   of6-whole-name-on-main      F3   naming runs as one main-thread item
//   of6-slices-no-guard         F3   naming slices without the tear guard
//   of6-guard-edit-revision     F3   the guard is (edit_revision, document_generation)
//   of6-guard-no-labels         F3   the guard drops label_revision
//   of6-light-pose-names        F3   every LightChanged counts as name-affecting
//   of6-name-fallback-one-item  F3   after 2 restarts the rest of the naming runs in one item
//   of6-name-order-sorted       F3   main requests names sorted, not in first-use order
//   of6-stock-cache-by-source   C1   the stock decode cache ignores the resource generation
//   of6-backdrop-key-no-deleted C1   the removed-backdrop key drops deleted_backdrop
//   of6-bake-memo-by-index      C2   the bake memo is keyed by body index, with no byte compare
//   of6-bake-assemble-reversed  C3e  the parallel bake assembles in reverse plan order
//   of6-cover-ring-by-count     A3a  the cover ring matches on block count only
//   of6-build-ranges-reversed   A3b  build()'s slab ranges are concatenated in reverse
//   of6-follow-twice            I4b  the poll item follows the drawn surface twice

#pragma once
// One actor's scene prop rows as one journaled edit (SE registers the kind; K3b calls
// it inside the kit compound). our notes
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <echo/persistence/project.hpp>
#include <echo_contracts.hpp>

namespace echo::persist {

// Addressed by id AND nodeid, like author_set_field, so the entry rebinds after a reopen.
Result<AuthoredCommand> author_set_scene_rows(ActorId, ActorNameHash, std::vector<model::ScenePropRow> next,
                                              std::vector<model::ScenePropRow> previous, std::string label);

// SEAMS-1b (FS_SEAMS1.md §16; plan §4.2a). One actor's scene node as one journaled edit, addressed by id
// AND nodeid like author_set_scene_rows. SE-R registers the kind (journal_scene_node.cpp); K3b calls it
// inside the kit compound (through kit_scene_rows_step) and duplicate calls it for the copy (G7).
Result<AuthoredCommand> author_set_scene_node(ActorId, ActorNameHash, std::optional<model::SceneNode> next,
                                              std::optional<model::SceneNode> previous, std::string label);

// G9 (audit F3): at the open of a project whose snapshot predates SE-R's section, give each live actor the
// scene_node that codecs::import_scene_sources derives from the stored scene body by nodeid (the same call
// the importer makes). No journal entry. An actor whose node is not in the body keeps none. Returns the
// number of actors given a node, with a Warning SCN.IMPORT.ROW_816 for each stored actor still left without one
// (an actor that already holds its node is never reported). Project open calls it (migrate_and_parse) for a
// snapshot older than 3.3 (from 3.3 a node-less actor was made so by an edit and stays so), with
// the project's journal, whose actor sets give every actor's slot at import, deleted ones included, so a
// shared import pose that lost a member resolves exactly; SG-REBUILD's check_scene_sources refuses
// SCN.GRAPH.NO_SOURCE on a Document that skipped it.
Result<std::size_t> migrate_scene_nodes(model::Document&, std::span<const JournaledCommand> journal = {});

// The actor-table slot each actor held before `journal`'s edits, deleted actors included: the journal's
// actor sets undone newest first on the slot numbers alone (an actor set keeps relative order and dense
// slots). An actor set that does not parse gives an empty map.
std::unordered_map<u64, u32> slots_before_journal(const model::Document&, std::span<const JournaledCommand> journal);

// migrate_scene_nodes' second half: each node goes to the live actor with that nodeid unless the actor
// already has one; a nodeid with no live actor (deleted since) is skipped. Returns the number given.
Result<std::size_t> fill_scene_nodes(model::Document&, std::vector<std::pair<u64, model::SceneNode>> nodes);

// G7 before G6: the nodeids that the stored scene body names as the graph parent of a shape node (types
// 6-10). Duplicating such an actor leaves its shapes behind (SCN.SHAPES.NOT_COPIED).
Result<std::unordered_set<u64>> stored_shape_parents(const model::Document&);

}  // namespace echo::persist

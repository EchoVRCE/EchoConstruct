#pragma once
// X1b (SCRIPTING_V3 §4.3): structural edits of a stock script, made on its lifted (node, pin) -> target
// exit table and exported through X1a's generated next_node. The stock node bodies are never touched,
// so a node whose class the PDB does not name is edited exactly like any other.

#include <echo/scripting/lift_facts.hpp>
#include <echo/scripting/nextnode_patch.hpp>
#include <echo/scripting/script_module.hpp>
#include <echo/scripting/script_rekey.hpp>

#include <echo_contracts.hpp>

#include <filesystem>
#include <string_view>

#include <span>
#include <vector>

namespace echo::script {

enum class StockEditKind : u8 { Rewire, Bypass, DisableBranch, DeleteNode };

// Rewire: the exit (node, pin_key) goes to `to`. DisableBranch: the exit (node, pin_key) ends.
// Bypass: every exit into `node` goes to the node's one successor instead.
// DeleteNode: every exit into `node` goes to its one successor, or ends when it has none or several;
// the node's own exits are dropped.
struct StockEdit {
    StockEditKind kind{};
    u64           node{};
    u64           pin_key{};
    u64           to{};
};

// What next_node answers for an exit with no row, in the stock function and in X1a's lookup alike.
inline constexpr u64 kExitEnds = ~u64{0};

// Edits apply in order, each to the table the previous one left. Refuses SCR.EDIT.NO_EXIT (no row for
// the named exit), SCR.EDIT.TARGET (rewire to 0 or to the end sentinel), SCR.EDIT.NO_INCOMING (bypass
// or delete of a node no exit reaches: an event starts it, and the table cannot skip that start),
// SCR.EDIT.FORK (bypass of a node with several successors) or SCR.EDIT.LOOP (bypass of a node whose
// only successor is itself).
Result<std::vector<LiftedExitEntry>> apply_stock_edits(std::span<const LiftedExitEntry> stock,
                                                       std::span<const StockEdit> edits);

// The edited table through X1a: patch_next_node, then verify_next_node_patch against the stock DLL.
Result<NextNodePatch> export_stock_edits(const ScriptModule& stock, std::span<const LiftedExitEntry> table,
                                         std::span<const StockEdit> edits);

// X1c: the project's stored list for `asset` (empty when it has none), and the stored form of a list.
std::vector<StockEdit>             stock_edits_of(const model::Document&, u64 asset);
std::vector<model::StockGraphEdit> stored_stock_edits(std::span<const StockEdit> edits);

enum class StoredEditsMutant : u8 { None, IgnoreStored };

// Every script with stored edits ships its X1a-patched module: patched in place when `shipped` already
// carries it, else read from the corpus and appended under override_alias(map_name, asset). Returns the
// number of edited scripts. Refuses SCR.EDIT.NO_SCRIPT, or the lift's, X1b's or X1a's refusal. The
// harness mutant IgnoreStored ships the stock table instead of the stored edits.
Result<std::size_t> ship_stock_graph_edits(const model::Document&, const std::filesystem::path& corpus,
                                           std::string_view map_name, std::vector<ShippedScript>& shipped,
                                           StoredEditsMutant mutant = StoredEditsMutant::None);

}  // namespace echo::script

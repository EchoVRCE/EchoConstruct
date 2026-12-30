#pragma once
// "Open as graph" for any stock script, read from the user's own game files at runtime: the
// script's container (DLL + PDB) goes through the C++ lifter -- the exit table, the data edges, the
// literal pool from the image, the flow facts -- and then graph_import. Nothing game-derived ships
// with the editor. A script the lifter cannot read whole is refused with the reason (which node
// kinds or entries it cannot read yet), never opened as a partial graph.
#include <echo/scripting/data_edges.hpp>
#include <echo/scripting/flow_facts.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/op_lift.hpp>
#include <echo/scripting/stock_edits.hpp>

#include <iosfwd>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace echo::script {

struct StockLift {
    u64         asset{};
    std::string graph;    // the imported AuthoredGraph's text; empty when refused
    std::string reason;   // why it does not lift fully yet; empty when complete
    std::string look;     // the graph's text when it may be looked at but not opened: a rebuilt copy isn't proven equal
    double      millis{}; // lift time, measured when the lift ran (0 for a cache hit)

    bool complete() const noexcept { return reason.empty() && !graph.empty(); }
};

// Changes whenever a lift could come out differently: the format number, the node kinds with a
// recognizer (flow_node_kinds), and the identity of the binary holding the lifter. The first two are
// fixed for one binary, so the version is that binary's link stamp (a) and image size (b); {0, 0} when
// the binary cannot be read. `<<` writes the cache line's text: "format <n>; kinds <k,...>; image <a>-<b>".
struct LiftVersion {
    u32 a = 0, b = 0;
    auto operator<=>(const LiftVersion&) const = default;
};
LiftVersion stock_lift_version();
std::ostream& operator<<(std::ostream&, LiftVersion);

// Lifts one container. `catalog` is the editor's node catalogue (its schema sizes the literal pool).
// A graph that carries Raw nodes, functions, variables or edges is not editable, so it is refused
// with what keeps it Raw. `keep_raw_graph` keeps that refused graph's text in `graph` (the harness
// compares it with the committed imports); every other refusal leaves `graph` empty.
// `operator_lift` false is the ablation that leaves operator chains as roots (the gate's must-fail).
StockLift lift_stock_script(std::vector<u8> container, u64 asset, const NodeCatalog& catalog, bool keep_raw_graph = false,
                            bool operator_lift = true, std::span<const StockEdit> steps = {});

// The graph of the game's script `asset` as an export changed it: `dll` is the changed copy, read through the PDB beside
// the game's own. The project's rewired steps come from the document: the copy holds them in a function of its own,
// which the lifter doesn't read.
StockLift lift_changed_script(const model::Document&, const std::filesystem::path& corpus, u64 asset, std::span<const u8> dll,
                              const NodeCatalog& catalog);

// lift_stock_script's lift with the ScriptGraph it imported from: `lifted` and `applied` are what the
// recompile oracle drives both modules by. `lifted` is partly written when `reason` is not empty.
struct StockGraphLift {
    ScriptGraph lifted;
    FlowApplied applied;
    std::string graph;
    std::string reason;
    bool        raw_only{};   // refused only because the imported graph carries Raw parts
    bool        flow_applied{};   // `lifted` holds the whole lift: only the import (or its Raw parts) refused it
};
// `plant_flow` edits the flow facts before they are applied: a harness mutation (import-all --mutate flow-pin).
// `steps` are made on the exit table read from the script, so the graph is wired as they leave it.
StockGraphLift lift_stock_graph(std::vector<u8> container, u64 asset, const NodeCatalog& catalog, bool keep_raw_graph = false,
                                bool operator_lift = true, void (*plant_flow)(FlowFacts&) = nullptr,
                                std::span<const StockEdit> steps = {});

// The data-side facts of a lift, as the harness's ingest reads them from the committed JSON and the
// operator table beside it. With no table (null), operator chains stay roots, which graph_import refuses
// by node. False with `why` on a record the ingest would also refuse.
bool add_data_facts(const DataEdgeLift&, const OperatorLift*, LiftFacts&, std::string& why);

// Census attribution (switch helper_census_attribution): why a helper-class node survives Raw.
// "helper <friendly> inside <accessor>: <reason>" when the node is a local of an accessor whose operator
// lift failed (the first such accessor in `facts.bodies` order); empty otherwise, or with the switch off.
// The census class of a named cause is HELPER/<trimmed reason>: the reason cut at its first '(' or ';', trailing
// ' ', ':' and ',' dropped, capped at 70 characters (lift_blockers trimmed_class); an unnamed one is HELPER/none <CLASS>.
std::string helper_survival_cause(const LiftFacts& facts, const OperatorLift& ops, NodeId node, std::string_view friendly);

// The bytes behind each constant-table literal the assembled graph names, read from the module.
void fill_literal_pool(ScriptGraph&, const SchemaTable&, const ScriptModule&);

// The disk cache: one file per (container SHA-256, asset). A file written under another
// stock_lift_version() is stale and reads as nullopt.
std::filesystem::path stock_lift_cache_file(const std::filesystem::path& dir, std::string_view container_sha256, u64 asset);
std::optional<StockLift> read_stock_lift_cache(const std::filesystem::path& file, LiftVersion version);
bool write_stock_lift_cache(const std::filesystem::path& file, LiftVersion version, const StockLift&);

std::string container_sha256(std::span<const u8> bytes);

}  // namespace echo::script

#pragma once

// The editor-side script graph -- the full-fidelity model requirement 5 authors and requirement 5's
// import path reconstructs into.
//
// ★ THE DATA TYPES NOW LIVE IN THE FROZEN CONTRACT, not here. `script::NodeId`, `ExitPin`,
//   `NodeInst`, `Transition`, the five edge kinds, `Place`, `ReferentRef` and the rest are declared
//   once in `design/contracts/echo_contracts.hpp` §7 and used directly by this module. They used to
//   be declared twice -- once there in a narrowed form that could not hold a reconstructed graph,
//   and once here in the form the corpus actually needs -- and a bridge converted between them. Two
//   structs that must agree are how they stop agreeing; the contract was widened instead (ruling
//   R-SCR-1) and the duplicates are gone.
//
// What remains here is what the CONTRACT should not carry: the editor's own invariants, the
// canonical exit-table emission, and the model of next_node.
//
// Nothing here degrades silently (`06` §8). Every operation that cannot represent what it was handed
// returns a Blocking Diagnostic naming the asset, the node, the pin and the reason.

#include <echo_contracts.hpp>

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <map>
#include <utility>
#include <vector>

namespace echo::script {

// The names this module and its harnesses have always used for the contract's types. Aliases rather
// than copies, so there is exactly one definition to keep correct.
using NodeInstance       = NodeInst;
using ExecutionEdge      = Transition;
using ScriptVariable     = Variable;
using FunctionDefinition = FunctionDef;
using GraphAttachment    = Attachment;

// The canonical node ordering. SIGNED, and that half is an ENGINE property: `next_node`'s pivot
// chain is a descending sequence of `jg` comparisons, which is strictly descending only under a
// signed reading. Pin keys, which share the same table, are dispatched by EQUALITY in the engine and
// are ordered unsigned BY OUR CHOICE -- the `signed-pin-order` ablation holds emit and lookup to the
// same choice, which is a different kind of claim and is stated as one.
bool node_id_less(NodeId, NodeId) noexcept;

// FALSE for Rotation alone (`06` §6.2.4). Offering a field that cannot be emitted is the
// silent-degradation failure §8 bans, one layer up from the export path.
bool var_kind_authorable_per_instance(VarKind) noexcept;

std::string_view var_kind_name(VarKind) noexcept;
std::optional<VarKind> var_kind_from_name(std::string_view) noexcept;
std::string_view referent_class_name(ReferentClass) noexcept;
std::string_view place_kind_name(PlaceKind) noexcept;

// The lift's own tag spellings, resolved rather than assumed. `node` and `port` are one layout under
// two spellings; anything else returns nullopt and the caller must refuse, not skip.
std::optional<PlaceKind> place_kind_from_tag(std::string_view) noexcept;

// Lower-case `0x`-prefixed, minimal width -- the spelling the PDB uses in `execute_node_<hex>`, so a
// diagnostic naming a node can be grepped straight against the symbol table.
std::string hex64(u64);
std::string node_name(NodeId);

// The per-thread block: userdata at 0, refcount at 8, then one int counter per while/for node from
// offset 12, rounded up to 8 (567 of 567 shipped PDBs). NOT always 16 -- getting it wrong is silent
// heap corruption (S1, BLOCKING).
struct ThreadSizing {
    u32 while_count{};
    u32 for_count{};
    u32 thread_count{};   // 0: sized from the autorun entries and the event listeners
    u32 thread_data_count{};   // 0: one per thread
};

// The join counters (one per FLOW_JOIN node, ahead of the while counters) and the repeat counters (one per
// FLOW_REPEAT node, after the for loop counters) count too.
constexpr u32 thread_data_len(const ThreadSizing& s, std::size_t flow_counters = 0) noexcept {
    return (12u + 4u * (s.while_count + s.for_count + static_cast<u32>(flow_counters)) + 7u) & ~7u;
}

// One write_log call a node's own body makes besides the engine's messages: stock's per-node debug
// trace. Logging is behaviour, so a recompile writes the same calls with the same arguments.
struct TraceArg {
    enum class Kind : u8 { Text, Int, Member, Data, Computed };
    Kind        kind{};
    std::string text;      // Text: the literal. Member, Data: the node's or EXECUTION_DATA's member, read as 8 raw bytes.
                           // Computed: the operator DAG (op_lift.hpp) an accessor computes for the line
    u64         value{};   // Int: the 32-bit value. Data: the byte offset of those 8 bytes inside the member
    u32         width = 8; // Data: fewer bytes are the whole of an unsigned member, zero-extended to the int stock passes
    friend bool operator==(const TraceArg&, const TraceArg&) = default;
};
struct TraceCall {
    u64                   node{};
    bool                  after_inputs{};   // false: the body's first act; true: right before Execute
    i32                   level{};
    std::string           format;
    std::vector<TraceArg> args;
    std::string           accessor;         // non-empty: the input of `node` whose accessor opens with this call
    friend bool operator==(const TraceCall&, const TraceCall&) = default;
};

class ScriptGraph {
public:
    std::string asset;
    // Names of the project's own events (hash, "<map>/<local>"); the stock table spells the rest.
    std::vector<std::pair<u64, std::string>> event_names;

    std::vector<NodeInstance>      nodes;
    std::vector<ExecutionEdge>     execution_edges;
    std::vector<DataEdge>          data_edges;
    std::vector<VariablePortEdge>  variable_port_edges;
    std::vector<VariableWriteEdge> variable_writes;
    std::vector<LiteralBinding>    literal_bindings;

    std::vector<DerivedBinding> derived_bindings;
    std::vector<ExpressionRoot> expression_roots;
    std::vector<AccessorOrder>  accessor_orders;
    // A map maker's nodes: their inputs as the editor lists them, the order those that ask the engine run in where
    // `accessor_orders` gives none. Empty for a script as the game shipped it, whose order is never guessed.
    std::vector<AccessorOrder>  input_orders;
    // The On Events lowering folded into the node each leads to: (On Event, node that starts its listener).
    std::vector<std::pair<u32, u32>> folded_listeners;

    std::vector<ScriptVariable>     variables;
    std::vector<FunctionDefinition> functions;
    std::vector<GraphAttachment>    attachments;

    // GraphIR::literal_pool: the bytes behind each `is_rdata` ConstValue, keyed by its `bits`. A
    // lifted graph fills it from the shipped image; an authored graph picks its own keys.
    std::map<u64, std::vector<u8>> literal_pool;

    ThreadSizing thread_sizing;
    std::vector<SaveCounter> save_counters;   // GraphIR::save_counters
    std::vector<TraceCall>   node_traces;     // per-node write_log calls, each node's in call order
    // The nodes stock's event handler starts listeners at, in the order it tests them: two listeners
    // on one event start their threads, and run their gates, in this order.
    std::vector<NodeId> listener_order;

    // A stock script that shipped with no nodes: codegen rebuilds the same empty module instead of
    // refusing an empty graph.
    bool shipped_empty{};

    // `nodesize` is written by the ENGINE after setup_bindings and must be READ from graph->nodesize
    // (S1). It is a private optional with one setter whose name says where the value came from,
    // precisely so that a baked constant is not a value this type can quietly acquire: reading it
    // before the engine has supplied it is a Blocking diagnostic rather than a plausible zero.
    void set_nodesize_from_engine(u32 v) noexcept { nodesize_ = v; }
    Result<u32> nodesize() const;

private:
    std::optional<u32> nodesize_;
};

// -----------------------------------------------------------------------------
// Validation and emission
// -----------------------------------------------------------------------------

// Every invariant this model can be built to violate, checked with a Blocking Diagnostic that names
// the asset, the node and the reason. Codes are stable: SCR.<AREA>.<DEFECT>.
Status validate(const ScriptGraph&);

// One row of the next_node table the engine walks. TWO of these per authored edge.
struct ExitTableEntry {
    NodeId from;
    u64    pin_key{};
    NodeId to;
};

// The dual-key expansion, canonically ordered: `from` SIGNED, `pin_key` UNSIGNED. The two id spaces
// order differently and the order is not a caller's choice -- passing a comparator in is how a table
// ends up ordered one way and searched another.
Result<std::vector<ExitTableEntry>> emit_exit_table(const ScriptGraph&);

// The model of next_node: resolve one (node, pin) against a table emit_exit_table() produced. Takes
// the span rather than owning it so a harness can drive the PRODUCTION lookup against a
// DELIBERATELY MIS-ORDERED table and measure what the ordering rule prevents.
std::optional<NodeId> next_node(std::span<const ExitTableEntry>, NodeId from, u64 pin_key) noexcept;

}  // namespace echo::script

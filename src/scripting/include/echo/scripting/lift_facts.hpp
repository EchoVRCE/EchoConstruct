#pragma once

// Stage 2's OUTPUT and stage 3's INPUT (06 s6.2.6). `SCR-Reconstruct` has three stages and the
// middle one is a CODE LIFT, not a container parse: there is no container: the execution edge list
// is a compiled comparison tree, the data edges are compiled expression bodies and the constants are
// immediates inside them. This header is the seam between "what program analysis over the shipped
// machine code established" and "the editable graph those facts assemble into".
//
// The types below are deliberately CLOSE TO THE LIFT and deliberately NOT a graph: names arrive in
// the PDB's own spelling, ids arrive as raw 64-bit integers, and nothing is interpreted. Keeping the
// two apart is what lets stage 3 REFUSE a fact it cannot place instead of inventing a placement for
// it (s8).

#include <echo/scripting/graph.hpp>

#include <optional>
#include <string>
#include <vector>

namespace echo::script {

// One row of the lifted next_node table: the raw (node, pin) -> target the comparison tree encodes.
// The pin field is a SINGLE integer that is either a small ordinal or a 64-bit port-name hash --
// which is why kExitPinOrdinalCeiling exists and why the harness publishes the gap it sits in.
struct LiftedExitEntry {
    u64 from{};
    u64 pin_key{};
    u64 to{};
};

// A "pin otherwise" exit: a path where the node was pinned to one value and the pin was left free.
// The shipped corpus contains ZERO of these (0 of 567), so stage 3 has no tested way to place one
// and refuses rather than carrying an unexercised path (s8).
struct LiftedDefaultExit {
    u64 from{};
    u64 to{};
};

// An S_REGREL32 local inside one lifted body: the frame offset, the name, and the type class the
// TPI gives it. A node instance is a local named `node_<hex>`; a local named `node_<hex>_lambda` is
// an 8-byte closure CAPTURING that node and is not an instance of anything.
struct LiftedLocal {
    std::string name;
    std::string type_class;
    i32         frame_offset{};
    u32         size{};
    std::optional<u64> node;   // a producer that knows the node instance as a number sets it; else `name` is parsed
};

struct LiftedBody {
    std::string              proc;
    std::vector<LiftedLocal> locals;
    std::optional<u64>       node;   // the node this body executes, when the producer knows it; else `proc` is parsed
};

// A def-use over the frame map: one node's output port feeding another node's input port.
struct LiftedDataEdge {
    std::string src_node;
    std::string src_class;
    std::string src_port;
    std::string dst_node;
    std::string dst_class;
    std::string dst_port;
};

// A binding whose contributing places are named but whose combining operation was not lifted. NOT
// an edge (06 s6.2.2 consequence 2).
struct LiftedDerivedBinding {
    std::string        dst_node;
    std::string        dst_port;
    std::vector<Place> contributors;
};

struct LiftedVariableEdge {
    std::string var;
    std::string dst_node;
    std::string dst_port;
};

struct LiftedVariableWrite {
    std::string var;
    std::string body;      // the proc that performed the write
    Place       source;    // what it wrote: an immediate, a variable, an expression result, ...
};

// Where a constant sits in the shipped DLL (SCRIPTING_V3 S4): an immediate, written in place when
// edited, or a RIP-relative load of pooled .rdata, redirected when edited. Unresolved carries the
// SCR.PATCH.SITE_FORM reason.
enum class ConstSiteKind : u8 { Unresolved, Imm, Rdata };

struct ConstSite {
    ConstSiteKind kind{};
    u32  insn_rva{};          // the instruction holding the immediate or the disp32
    u32  insn_end_rva{};
    u32  file_offset{};       // of the immediate, or of the disp32
    u8   width{};             // bytes of the immediate, or of the value inside the loaded block
    u32  target_rva{};        // Rdata: the block the load reads
    u8   load_width{};        // Rdata: bytes the load reads
    u8   lane{};              // Rdata: byte offset of the value inside the block
    u32  rdata_refs{};        // Rdata: RIP-relative references to the block across the image
    bool imm_sign_extended{}; // an imm32 the CPU widens to 64 bits
    std::string why_not;
};

struct LiftedConstant {
    std::string dst_node;
    std::string dst_port;
    bool        is_rdata{};   // false: `bits` is the immediate. true: `bits` is an .rdata address.
    u64         bits{};       // UNSIGNED: a stock immediate reaches 0xFFFFFFFFFFFFFFFF.
    u32         store_rva{};  // the instruction that stores the value into the node (the lift's `addr`)
    std::optional<ConstSite> site;   // filled by locate_const_sites
};

struct LiftedExpressionRoot {
    std::string dst_node;
    std::string dst_port;
    std::string body;
};

// The order execute_node_<node> evaluates the node's accessors in, by port.
struct LiftedAccessorOrder {
    std::string              node;
    std::vector<std::string> ports;
};

struct LiftFacts {
    std::string asset;

    std::vector<LiftedExitEntry>       exit_table;
    std::vector<LiftedDefaultExit>     default_exits;
    std::vector<LiftedBody>            bodies;
    std::vector<LiftedDataEdge>        data_edges;
    std::vector<LiftedDerivedBinding>  derived_bindings;
    std::vector<LiftedVariableEdge>    variable_edges;
    std::vector<LiftedVariableWrite>   variable_writes;
    std::vector<LiftedConstant>        constants;
    std::vector<LiftedConstant>        accessor_arguments;   // an input's own literal, which its accessor reads as its float argument
    std::vector<LiftedExpressionRoot>  expression_roots;
    std::vector<LiftedAccessorOrder>   accessor_orders;
    std::vector<TraceCall>             traces;
};

// Stage 3: the facts become an editable graph, or the assembly refuses and says which fact it could
// not place. It NEVER drops a fact and it never invents one. Two laws it depends on, both measured
// over the whole shipped corpus rather than assumed:
//   * per (source, target), the ordinal-keyed and hash-keyed entry counts are EQUAL -- 59,269 of
//     59,269 groups -- which makes the dual-key pairing total and the emitted table exact;
//   * a node id carries ONE type class -- 52,992 of 52,992 locals -- so declaring a node from any
//     body that mentions it is well defined.
Result<ScriptGraph> assemble_graph(const LiftFacts&);

// The `node_<hex>` / `node_<hex>_lambda` spelling, parsed rather than assumed. Returns nullopt for
// anything else, which the caller must treat as a refusal and not as a skip.
struct ParsedLocalName {
    NodeId node;
    bool   is_lambda_capture{};
};
std::optional<ParsedLocalName> parse_local_name(std::string_view) noexcept;

// `variable_<kind>_<hash>` and the four non-variable object spellings the corpus also puts in the
// variable channels. Returns nullopt for anything else -- again a refusal, never a skip.
std::optional<ReferentRef> parse_referent(std::string_view);

}  // namespace echo::script

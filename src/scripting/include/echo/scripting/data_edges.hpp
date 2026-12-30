#pragma once

// The data-edge lift: the C++ port of recon/script_data_edges/dataflow.py and the row assembly of
// lift_all.py. Per `execute_node_<id>` / `expression_<id>_<port>` body, an abstract interpreter over the
// decoded x86-64 names where each byte a node's input port receives came from, using the PDB's frame
// locals (S_REGREL32, typed by TPI) and the TPI members of each node class (its ports).
//
// A source is written in one canonical text form, shared with tools/script_data_edges_rows.py:
//   unknown | conflict | node:<local>:<class>:<port> | var:<name> | const:<bits>:<width>[:<at>]
//   | rdata:<rva>[:<width>[:<at>]]
//   | expr:<body> | other:addr | derived:{<contributor>,...}
// where a contributor is port:<local>:<class>:<port>, var:<name>:0, rdata:<rva>:0 or expr:<body>:0,
// sorted. An absent port name is written "-". A variable write's <at> is the variable's byte the store
// lands on (a vector lane), written only when it is not the first.

#include <echo/scripting/lift_facts.hpp>
#include <echo/scripting/script_module.hpp>

#include <map>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace echo::script {

struct DataEdgeRow {
    std::string                proc;
    bool                       derived{};
    std::string                src_node, src_class;   // node-to-node edge
    std::optional<std::string> src_port;
    std::vector<std::string>   contributors;          // derived edge, sorted
    std::string                dst_node, dst_class;
    std::optional<std::string> dst_port;
    u32                        addr{};
};

struct VariableEdgeRow {
    std::string                proc, var, dst_node, dst_class;
    std::optional<std::string> dst_port;
    u32                        addr{};
    std::string                component;   // a 4-byte port fed one lane of a vector variable ("y"); empty: the whole value
};

struct ConstantRow {
    std::string                proc;
    bool                       is_rdata{};
    u64                        bits{};     // the immediate, or the .rdata RVA of the value
    std::string                dst_node, dst_class;
    std::optional<std::string> dst_port;   // a vector literal binds per lane: `<port>.<lane>`
    u32                        addr{};
};

struct RootEdgeRow {
    std::string                proc, expr, dst_node, dst_class;
    std::optional<std::string> dst_port;
    u32                        addr{};
};

struct WiredPortRow {
    std::string proc, dst_node, dst_port;
    std::string source;
};

struct VariableWriteRow {
    std::string proc, var;
    std::string source;
    u32         addr{};
};

struct DataBodyRow {
    std::string              proc;
    std::string              error;    // empty when the body was analysed
    u32                      instructions{}, blocks{}, joins{};
    std::vector<LiftedLocal> locals;
    u32                      mem_named{}, mem_scratch{}, mem_unresolved{};
    std::map<i64, std::string> pins;   // shared frame base -> the class a function__ call names there
    bool                       writes_log{};   // calls the engine's write_log, a side effect no edge carries
    std::vector<i64>           log_levels;     // each write_log call's level, -1 when it is not a constant
    std::vector<TraceCall>     trace;          // the calls at a level other than 8, in call order
    std::string                trace_error;    // why one of them could not be lifted; empty when all were
    std::vector<TraceCall>     head_trace;     // an accessor's calls ahead of every other call: each port it computes opens with them
    std::vector<std::string>   called_accessors;   // the expression_ bodies it runs in place
};

// A member of the graph's EXECUTION_DATA (one script variable), from the PDB's TPI.
struct DataVariable {
    i64         off{};
    std::string name;
    i64         size{};
};

struct DataEdgeLift {
    std::string                   asset;
    std::vector<DataEdgeRow>      data_edges;
    std::vector<VariableEdgeRow>  variable_edges;
    std::vector<ConstantRow>      constants;
    std::vector<ConstantRow>      overwritten_constants;   // an input's constant the body then overwrites with a computed value
    std::vector<RootEdgeRow>      root_edges;
    std::vector<WiredPortRow>     wired_port_edges;
    std::vector<VariableWriteRow> variable_writes;
    std::vector<DataBodyRow>      bodies;
    std::vector<ConstantRow>      skipped_constants;   // a constant lane under a wired port: the setup of its accessor's buffer, or the literal where nothing calls that accessor
    std::vector<DataVariable>     data_variables;   // EXECUTION_DATA's members, as the lift places loads and stores
};

DataEdgeLift lift_data_edges(const ScriptModule&);
// rva -> the classes whose own Execute the module compiled there (identical bodies fold onto one rva)
std::unordered_map<u32, std::vector<std::string>> in_module_executes(const ScriptModule&);

// Every row as one tab-separated line, sorted: the form the differential test compares.
std::vector<std::string> data_edge_rows(const DataEdgeLift&);

// The constants each node input receives, with their instruction sites located in the DLL
// (`locate_const_sites`): what the script-points overlay draws and edits.
LiftFacts lift_constants(const ScriptModule&);
LiftFacts lift_constants(const ScriptModule&, const DataEdgeLift&);   // reuses an existing lift

// The members of each named struct the PDB defines, by offset; a name the PDB lacks has no entry.
std::unordered_map<std::string, std::vector<DataVariable>> pdb_struct_members(const ScriptModule&, std::span<const std::string> names);

}  // namespace echo::script

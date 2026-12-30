#pragma once
// recon/script_flow/flow_facts.py read from the shipped machine code instead of text: the
// graph-level header (thread counts, the node ids the two graph entries start threads at) and the
// per-body node kinds, one recognizer per kind (src/scripting/flow_kinds), and the two tables:
// event_handler's listeners and script_function_call's functions (flow_tables.cpp). apply_flow_facts
// turns a full set of facts into the flow side of a lifted graph.

#include <echo/scripting/graph.hpp>
#include <echo/scripting/script_module.hpp>

#include <iosfwd>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace echo::script {

// init_checkpoint starts and runs a thread at `node` when the level starts from the named checkpoint.
struct CheckpointEntry {
    u64 checkpoint = 0;
    u64 node = 0;
};

struct FlowHeader {
    std::optional<u32> thread_count;       // script_get_thread_count's constant
    std::optional<u32> thread_data_count;  // script_get_thread_data_count's constant
    std::vector<u64>   autorun;            // start_thread ids in init_autorun, in call order
    std::vector<u64>   initialize;         // start_thread ids in init_run_initialize_threads
    std::vector<u64>   run;                // start_thread ids in init_run
    std::vector<CheckpointEntry> checkpoints;   // init_checkpoint's tests in their order; lift_flow_facts fills it
    // `ENTRY_SHAPE: <function>` when an entry starts a thread at an id this cannot read; that id is
    // left out of the list rather than guessed.
    std::vector<std::string> residue;
};

FlowHeader lift_flow_header(const ScriptModule&);

// The header as sorted tab-separated rows, one per line, the form tools/script_flow_rows.py writes the
// committed facts in: `thread_count\t<n|null>`, `thread_data_count\t<n|null>`, `autorun\t<i>\t0x<id>`,
// `initialize\t<i>\t0x<id>`, `run\t<i>\t0x<id>`, `checkpoint\t<i>\t0x<checkpoint>\t0x<id>`, `residue\t<text>`.
void write_flow_header_rows(std::ostream& out, const FlowHeader&);

// The graph entries whose flow no recognizer reads yet, each as "<what> (<function>)": an init_run body
// that does more than return. Empty when it carries no code.
std::vector<std::string> unmodelled_entries(const ScriptModule&);

// The ids init_run starts threads at, when its body does nothing else (empty when it only returns);
// nullopt for any other body, or with lift switch entry_init_run off.
std::optional<std::vector<u64>> init_run_entries(const ScriptModule&);

// A flow fact's value (FW-HEXFIX row 17). Readers take the typed parts. The committed facts' text form
// (script_flow_rows.py's) exists only in operator<<: text as it is, bits as "0x" and lowercase
// digits, an integer in decimal, bytes as two lowercase digits each. Inside a list or an object, text, bits
// and bytes are quoted, and members keep the order they were added in, which is the committed order.
class FactValue {
public:
    enum class Kind : u8 { Text, Bits, Int, Bool, Bytes, List, Run, Object };

    FactValue() = default;
    FactValue(std::string text) : text_(std::move(text)) {}   // NOLINT(google-explicit-constructor)
    FactValue(const char* text) : text_(text) {}               // NOLINT(google-explicit-constructor)
    explicit FactValue(std::string_view text) : text_(text) {}

    static FactValue bits(u64 value);   // a 64-bit word: an id, hash or count
    static FactValue integer(i64 value);
    static FactValue boolean(bool value);
    static FactValue bytes(std::string_view raw);
    static FactValue list();     // [a,b]
    static FactValue run();      // a,b with no brackets
    static FactValue object();   // {"key":value,...}

    FactValue& add(FactValue item);                     // to a list or a run
    FactValue& add(std::string key, FactValue value);   // to an object

    Kind kind() const noexcept { return kind_; }
    const std::string& text() const noexcept;   // a Text's text; empty for the other kinds
    std::optional<u64> bits_value() const noexcept;
    std::optional<i64> int_value() const noexcept;
    std::optional<std::string_view> bytes_value() const noexcept;
    bool is_true() const noexcept;                          // a Bool that is true
    const std::vector<FactValue>& items() const noexcept;   // a list's or a run's items; an object's values
    const FactValue* member(std::string_view key) const noexcept;

    friend bool operator==(const FactValue&, const FactValue&) = default;
    friend std::ostream& operator<<(std::ostream& out, const FactValue& value);

private:
    void write(std::ostream& out, bool quoted) const;

    Kind                     kind_ = Kind::Text;
    std::string              text_;     // Text, Bytes
    u64                      number_ = 0;   // Bits, Int (two's complement), Bool
    std::vector<FactValue>   items_;
    std::vector<std::string> keys_;     // an object's member keys, beside items_
};

struct FlowNodeRow {
    std::string fn;     // execute_node_<hex>
    std::string kind;   // flow_facts.py's kind
    std::map<std::string, FactValue> fields;   // flow_facts.py's per-kind keys
};

struct FlowNodes {
    std::vector<FlowNodeRow> nodes;
    std::vector<std::string> unrecognized;   // bodies no recognizer claimed; nothing is guessed for them
    std::string              reason;         // why this script has unrecognized bodies, empty when none
};

FlowNodes lift_flow_nodes(const ScriptModule&);
// Census: the PDB names a node body references (direct call and jmp targets and rip-relative operands,
// procedures and data symbols alike), each once, in code order. Empty when the body has no bounds.
std::vector<std::string> body_references(const ScriptModule&, std::string_view fn);

// `node\t<fn>\t<kind>` plus `\t<key>=<value>` per field in key order, and `unrecognized\t<fn>`; sorted,
// one per line.
void write_flow_node_rows(std::ostream& out, const FlowNodes&);

struct FlowKind {
    std::string_view kind;
    bool             recognized;   // false: in the dispatch order, no recognizer yet
};

std::vector<FlowKind> flow_node_kinds();   // dispatch order


struct FlowParam {
    u64     name = 0;
    VarKind kind{};
    u32     offset = 0;   // in the function's parameter block
    u32     size = 0;
    bool    actor_name = false;   // an 8-byte Symbol whose type table says `actorname`
};

struct FlowFunction {
    u64                    name = 0;
    u64                    start = 0;
    u32                    limit = 0;
    u64                    full_start = 0;   // where up to full_limit more calls start once `limit` run
    u32                    full_limit = 0;
    std::string            display;
    std::vector<u64>       accepted;
    std::vector<FlowParam> params;   // in the exported name/type tables' order
    std::vector<u64>       paramnames, paramtypes;   // the exported tables as the image holds them
};

struct FlowListener {
    u64                node = 0;
    u64                event = 0;
    u64                limit = 0;
    std::optional<u64> component, actor_const;
    std::string        gate;        // empty, or the gate's form (`shouldexecute`)
    std::optional<u64> gate_node;   // whose accessor gates it, when not the listener's own node
    std::string        actor_var;   // the variable naming the listened actor, if any
    std::string        component_var;   // the variable naming the listened component, if any
    bool               component_expression = false;   // the component is what the node's `component` accessor returns
    bool               actor_expression = false;       // the actor is what the node's `actor` accessor returns
    std::string        counter;     // the EXECUTION_DATA member counting its running threads
    bool               once = false;   // an ending thread is not counted back: `limit` starts in all
};

// One event_handler increment of a wait-for-event node's counter, for each thread standing on the node.
struct FlowResume {
    u64                event = 0;
    std::string        counter;           // the `event_<node>` member it increments
    bool               guarded = false;   // a test other than one actor filter guards the increment
    std::string        actor_var;         // the filter's actor: a variable, as a listener's `actor_var`
    std::optional<u64> actor_const;       // or a node id, as a listener's `actor_const`
};

struct FlowFacts {
    FlowHeader                header;
    std::vector<FlowFunction> functions;
    FlowNodes                 nodes;
    std::vector<FlowListener> listeners;
    std::vector<FlowResume>   resumes;
    // `LISTENER_SHAPE: ...`, `EXPR_DEP: ...` or `FUNCALL_RUNTIME: ...` for each listener or function the
    // tables cannot read; it is left out of its table rather than guessed.
    std::vector<std::string>  table_residue;
    // Every `event_<key>` and `delegate_<group>_<key>` member of EXECUTION_DATA: save_graph writes each,
    // whether or not a listener counts with it.
    std::vector<std::string>  counter_members;
    // Every EXECUTION_DATA member allocate_graph stores a value into, as its whole bytes (the block is
    // zeroed first); `VAR_DEFAULTS: ...` when a store cannot be read.
    std::map<std::string, std::vector<u8>> variable_defaults;
    std::vector<std::string>               defaults_residue;
    // The id key script_set_variable accepts in place of each variable's name, by name hash. A variable
    // stock never reaches by id (no compare, or the compare folded away behind an equal earlier key)
    // has none. `ID_KEYS: ...` when the compare chain cannot be read.
    std::map<u64, u64>                     variable_id_keys;
    // The types (typehash) of the variables that own those keys, by name hash: variables of two types may share a name.
    // Empty where the chain's type compare was not read.
    std::map<u64, std::set<u64>>           id_key_types;
    std::optional<u64> id_key_of(std::string_view member) const;   // of `variable_<kind>_<hash>`
    std::vector<std::string>               id_keys_residue;
    // Every EXECUTION_DATA member named `variable_*`, in offset order: the engine sets and gets each
    // one by name whether or not a node reads it.
    std::vector<std::string>               data_variables;
};

namespace detail {
inline bool g_mutant_delegate_word_is_a_name = false;   // must-fail lever: "delegate" anywhere in a refusal is taken for the name
}

// True when the text script_function_call logs for a refused call marks a delegate function, which a
// FunctionDefinition cannot hold. "delegate" inside the function's own name marks nothing.
bool refusal_marks_delegate(std::string_view text);

// Everything above read from one module: header, node kinds, listeners and functions.
FlowFacts lift_flow_facts(const ScriptModule&);

// A variable as its module declares it. `member` is its EXECUTION_DATA name ("variable_real_<hash>").
struct ModuleVariable {
    std::string        member;
    std::optional<u64> id;        // the id a level's script row stores it under; none: no row reaches it by id
    std::vector<u8>    start;     // what allocate_graph stores into it; empty: zero
    bool               written{};   // a node of the script writes it
    std::vector<std::pair<std::string, std::string>> reads;   // the node class (upper case) and port it feeds
};
struct ModuleVariables {
    std::vector<ModuleVariable> rows;
    std::string                 residue;   // why the ids or start values could not be read; then there are no rows
};
ModuleVariables lift_variables(const ScriptModule&);

// `listener\t<node>` plus `\t<key>=<value>` for each set field in key order (actor_const, actor_var,
// component, component_var, counter, event, gate, limit); `function\t<name>` plus accepted, display, limit, paramnames,
// params, paramtypes and start; `table_residue\t<class>` per residue, its detail dropped. One per line:
// functions, then listeners, then residue, each in lift order; a text comparison sorts the lines.
void write_flow_table_rows(std::ostream& out, const FlowFacts&);
// A residue reduced to the class both this and flow_facts.py name the same way.
std::string table_residue_class(std::string_view residue);

struct FlowEvent {
    u64                name = 0;
    std::string        actor_var;
    std::optional<u64> component, actor_const;
    bool               gated = false;
    std::string        component_var;
};

struct FlowApplied {
    std::vector<FlowEvent> events;             // one per listener, by node id
    std::set<u64>          inlined_branches;   // Branch nodes whose condition MSVC inlined
};

// The save-stream place of a listener counter member: `event_<key>`, `delegate_<group>_<key>` or
// `variabledelegate_<node>_<key>`, with `node` left 0. Empty for any other name.
std::optional<SaveCounter> save_counter_of(std::string_view member);

// "N node bodies not yet recognized: kinds <kinds with no recognizer yet>", or empty when every body
// is recognized.
std::string unrecognized_summary(const FlowNodes&);

// Gives a lifted graph its flow: an intrinsic node gets its FLOW_* class and parameters, a Bind node
// the lift left unnamed gets its class, and the graph gets its thread counts and functions. False
// with `why` naming what is not modelled; the graph is then partly written and must be dropped.
bool apply_flow_facts(ScriptGraph&, const FlowFacts&, FlowApplied&, std::string& why);

}  // namespace echo::script

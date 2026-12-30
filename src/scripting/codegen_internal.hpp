#pragma once

// Shared by the codegen translation units. Not part of the module's public surface.

#include <echo/scripting/codegen.hpp>
#include <echo/scripting/lift_switches.hpp>

#include <bit>
#include <functional>
#include <map>
#include <optional>
#include <ostream>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace echo::script::detail {

// A Call External Function argument computed by a wire. Stock evaluates it through the call node's own
// accessor on input `params_<k>_<kind>value`, k the argument's position; the lowered node marks that
// argument `external.arg.<k>.expression` with the value's type code.
struct ExternalParamKind {
    std::string_view word;
    int              type_code;
    u32              size;
};
inline constexpr ExternalParamKind kExternalParamKinds[] = {{"int", 0, 4}, {"real", 1, 4}, {"symbol", 2, 8}, {"symbol", 3, 8}, {"bool", 4, 1}, {"string", 6, 64}, {"flag", 4, 1}, {"real3", 8, 12}, {"actor", 7, 24}};

inline const ExternalParamKind* external_param_kind(int type_code) {
    for (const ExternalParamKind& k : kExternalParamKinds) {
        if (k.type_code == type_code) return &k;
    }
    return nullptr;
}

inline std::string external_param_input(std::size_t k, const ExternalParamKind& kind) {
    return "params_" + std::to_string(k) + "_" + std::string(kind.word) + "value";
}

// The position and kind back from such an input; nullopt for any other port.
inline std::optional<std::pair<std::size_t, const ExternalParamKind*>> parse_external_param_input(std::string_view port) {
    constexpr std::string_view prefix = "params_", suffix = "value";
    if (!port.starts_with(prefix) || !port.ends_with(suffix)) return std::nullopt;
    std::size_t at = prefix.size(), k = 0;
    if (at == port.size() || port[at] < '0' || port[at] > '9') return std::nullopt;
    for (; at < port.size() && port[at] >= '0' && port[at] <= '9'; ++at) k = k * 10 + static_cast<std::size_t>(port[at] - '0');
    if (at == port.size() || port[at] != '_' || port.size() < at + 1 + suffix.size()) return std::nullopt;
    const std::string_view word = port.substr(at + 1, port.size() - at - 1 - suffix.size());
    for (const ExternalParamKind& kind : kExternalParamKinds) {
        if (kind.word == word) return std::pair{k, &kind};
    }
    return std::nullopt;
}

// The params input a computed argument goes back on: a flag argument has a bool's type code, so the
// import marks it (`<argument port>.flag`). nullptr for a mark on any other kind.
inline const ExternalParamKind* marked_param_kind(const ExternalParamKind* kind, bool flag) {
    if (!flag || kind == nullptr) return kind;
    for (const ExternalParamKind& k : kExternalParamKinds) {
        if (k.word == "flag") return k.type_code == kind->type_code ? &k : nullptr;
    }
    return nullptr;
}

// Whether the params input of `input`'s kind carries a computed value of `type_code`. Stock reads a flag
// argument through `params_<k>_flagvalue` and a bool through `params_<k>_boolvalue`, both type code 4.
inline bool carries_type_code(const ExternalParamKind& input, int type_code) {
    const ExternalParamKind* source = external_param_kind(type_code);
    return source != nullptr && (source->word == input.word || input.type_code == type_code);
}

inline bool g_mutant_text_param_unpassable = false;   // must-fail: a text parameter has no params accessor kind

// The params accessor kind of a script function parameter (`params_<k>_flagvalue` for a flag); nullptr
// for a kind no accessor passes.
inline const ExternalParamKind* param_kind(VarKind k) {
    std::string_view word;
    switch (k) {
        case VarKind::Int:    word = "int"; break;
        case VarKind::Real:   word = "real"; break;
        case VarKind::Flag:   word = "flag"; break;
        case VarKind::Bool:   word = "bool"; break;
        case VarKind::Symbol: word = "symbol"; break;
        case VarKind::String:   // `params_<k>_stringvalue`, the 64-byte text
            if (g_mutant_text_param_unpassable) return nullptr;
            word = "string";
            break;
        case VarKind::Actor:    // `params_<k>_actorvalue`, the 24-byte actor a node computes
            if (lift_kind_off("call_argument_actor")) return nullptr;
            word = "actor";
            break;
        default:              return nullptr;
    }
    for (const ExternalParamKind& kind : kExternalParamKinds) {
        if (kind.word == word) return &kind;
    }
    return nullptr;
}

// The params accessor of a vector or rotation parameter, `params_<k>_real3value`: it computes the whole
// vector, and the graph holds one float root per component (`params_<k>_real3value.x`). Empty for a kind
// without components.
inline std::string vector_param_input(std::size_t k, VarKind kind) {
    const std::string_view word = kind == VarKind::Real2 ? "real2" : kind == VarKind::Real3 ? "real3" : kind == VarKind::Real4 ? "real4"
                                : kind == VarKind::Rotation ? "rotation" : "";
    return word.empty() ? std::string() : "params_" + std::to_string(k) + "_" + std::string(word) + "value";
}

// The value of a Call Function's `arg.<hash>.components` mark where a division the vector's components have
// in common runs, and logs a zero divisor, once per component; any other value runs it once.
inline constexpr u64 kSeparateDivides = 2;

// A Call Function node's port for the script function parameter `param`, `arg.<16 hex digits>`.
inline std::string call_argument_port(u64 param) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string port = "arg.0000000000000000";
    for (std::size_t i = port.size(); param != 0; param >>= 4) port[--i] = digits[param & 15];
    return port;
}

// The shipped debug name of a rad_hash, or nullptr.
const char* stock_debug_name(u64 hash);

Diagnostic block(std::string code, std::string subject, std::string message);
std::string hex_u64(u64 v);

// The shipped entry-point spelling, `execute_node_<hex>`; ours carries the same name.
std::string execute_symbol(NodeId);
const char* member_type(int type_code);

// S3 (codegen_flow.cpp): the thread pool, the graph entries and the intrinsic node bodies.
struct FlowPlan {
    std::string prelude;   // the event type and event_handler's declaration, ahead of the node bodies that send
    std::string runtime;   // start_thread, event_handler, init_autorun, execute_graph, init threads
    std::string init_checkpoint = "static void init_checkpoint(EXECUTION_GRAPH*, i64) {}\n";
    std::string function_exports;   // script_function_* and the manual-update entries
    std::unordered_map<u64, std::vector<std::string>> bodies;   // intrinsic node -> its whole body
    std::set<u64> deferred_writes;   // set-variable and Bind nodes that yield (-1) under needsdelayinit
    std::set<u64> early_yields;      // deferred Bind nodes that also yield before their first accessor
    std::vector<std::string> data_members;   // listener counters, appended to EXECUTION_DATA
    std::vector<u64> listened_events;   // the engine subscribes the script to these by name (slot 50 "events")
    // Every counter save/load write, at its place in stock's stream (GraphIR::save_counters): each
    // listener's flow_listener_i, then the counters stock keeps that no listener counts with.
    struct SavedCounter {
        std::string member;
        u64         group{};   // 0: the event section, keyed by `key`
        u64         key{};
        bool        variable{};   // the variable-delegate section, grouped by variable node
    };
    std::vector<SavedCounter> saved_counters;
    std::vector<u64> join_nodes;   // ascending: their counters lead EXECUTION_THREAD_DATA (12 of 12 scripts)
    std::vector<u64> while_nodes;   // ascending: their counters' order in EXECUTION_THREAD_DATA
    std::vector<u64> forloop_nodes;   // ascending, after every while counter (35 of 35 scripts)
    std::vector<u64> repeat_nodes;    // ascending, after every for loop counter (8 of 8 scripts)
    struct Shuffle {
        u64  node{};
        u64  count{};
        bool reshuffle{};
    };
    std::vector<u64> limit_nodes;     // ascending: stock's save order (6 of 6 in the one script with several)
    std::vector<Shuffle> shuffles;    // a single exit keeps no members; ascending by node: stock's initialize and save order (11 of 11 scripts)
    u32 thread_count{1};
    u32 thread_data_count{1};
    bool calls_external{};   // a FLOW_CALLEXTERNAL body uses the EXTERNALFUNCTIONNODE bindings
    std::vector<GeneratedModule::NodeShape> shapes;
};
bool is_flow_intrinsic(std::string_view type_class);
std::string while_counter(u64 node);   // the shipped member name, while_<hex>_count__
std::string forloop_counter(u64 node);   // forloop_<hex>_count__
std::string repeat_counter(u64 node);    // repeat_<hex>_count__
std::string join_counter(u64 node);   // wait_<hex>__
std::string limit_counter(u64 node);     // limit_<hex>
std::string shuffle_member(const char* part, u64 node);   // shuffle_<part>_<hex>: idx, rng or out
bool is_set_variable(const NodeInstance&);
Result<FlowPlan> plan_flow(const ScriptGraph&);

// S2 (codegen_vars.cpp): literals, variables, variable->port reads and variable writes.
struct VariablePlan {
    std::string globals;   // literal arrays, EXECUTION_DATA, allocate and the get/set dispatch
    // node -> statements run before its Execute; they fill the local `n` and may read `d`
    std::unordered_map<u64, std::vector<std::string>> node_inputs;
    // set-variable node (no Bind class) -> statements on `d`; the node then returns 0
    std::unordered_map<u64, std::vector<std::string>> writes;
    bool writes_start_threads = false;   // a write starts its variable's change listener (start_thread)
    std::vector<GeneratedModule::NodeShape> shapes;
    struct Saved {
        std::string member;   // the EXECUTION_DATA member, `variable_<kind>_<hash>`
        VarKind     kind;
        u64         name_hash;
    };
    std::vector<Saved> saved;   // every EXECUTION_DATA variable, in member order
};
// accessor_call_args: ExpressionPlan::accessor_call_args, the call of each accessor that takes an argument.
Result<VariablePlan> plan_variables(const ScriptGraph&, const SchemaTable&, const FlowPlan&,
                                    const std::unordered_map<std::string, std::string>& accessor_call_args);
const char* var_ctype(VarKind);   // nullptr: a kind codegen does not size
u64 var_typehash(VarKind);
inline constexpr u64 kActorNameTypehash = 0xE0B944DDE1E8C893ull;   // rad_hash("actorname")
inline u64 param_typehash(const FunctionParam& p) { return p.actor_name ? kActorNameTypehash : var_typehash(p.kind); }
unsigned var_size(VarKind);
// The EXECUTION_DATA members counting a function's running calls, and those started at its full_start.
std::string semaphore_member(u64 function);
std::string full_semaphore_member(u64 function);

inline bool g_mutant_vector_input_any_width = false;   // must-fail: a vector variable of any width fills a vector input

// A real2/real3/real4 variable fills an expression's vector input no wider than itself, by its
// first lanes: 85ff96ad's accessor copies three of a real4's into LERPCOLOR's 12-byte `from`.
inline bool variable_fills_vector_input(VarKind k, u32 input_size) {
    const bool vector = k == VarKind::Real2 || k == VarKind::Real3 || k == VarKind::Real4;
    return vector && (var_size(k) >= input_size || g_mutant_vector_input_any_width);
}

// save_graph / load_graph (codegen_saveload.cpp): the stream the engine keeps for checkpoints and rejoins.
std::string emit_save_load(const ScriptGraph&, const FlowPlan&, const VariablePlan&);
// One proof key per saved section kind that emit_save_load gives entries (S3 4.3 `save:` family).
std::vector<std::string> save_section_keys(const ScriptGraph&, const FlowPlan&, const VariablePlan&);

// S4 (codegen_expr.cpp): expression nodes, the data edges between them, and the
// `expression_<node>_<port>` accessors that feed a node's port or a variable write.
struct ExpressionPlan {
    std::string functions;   // the accessors; emitted after the types, before the node bodies
    // node -> statements that evaluate its expression ports into the local `n`, stock order
    std::unordered_map<u64, std::vector<std::string>> node_inputs;
    // accessor -> its call `(t, <the input's literal>)`, for an accessor that reads its second argument
    std::unordered_map<std::string, std::string> accessor_call_args;
    std::vector<GeneratedModule::NodeShape> shapes;
};
bool is_expression_node(const NodeInstance&, const SchemaTable&);
// Stock's EXECUTION_DATA member name for each variable_<kind>_<id> a trace argument names, by our member.
std::map<std::string, std::string> stock_variable_members(const ScriptGraph&);
// Writes the lifted write_log calls; a Member argument reads the node local `n`.
void emit_trace(std::ostream&, const std::vector<const TraceCall*>&, const std::map<std::string, std::string>& variable_members);
bool is_variable_reference(const NodeInstance&, const SchemaTable&);
std::set<u64> inlined_operands(const ScriptGraph&, const SchemaTable&);
std::string expression_symbol(NodeId, std::string_view port);
// Every node whose `shouldexecute` accessor gates a listener: a gated On Event's own, or the node a
// listener started elsewhere names by `gate.by`.
std::set<u64> listener_gates(const ScriptGraph&);
Result<ExpressionPlan> plan_expressions(const ScriptGraph&, const SchemaTable&);
// An expression root whose body the lifter turned into an operator DAG (`op:<type>;<node>;...`).
bool is_operator_body(std::string_view body);

// Timeline clips (codegen_timeline.cpp). A clip node carries its window as port values and its curves
// as `curve:` expression roots; it compiles to `execute_timeline_<id>_node` and the thread entry
// `execute_timeline_<id>` its SPAWN_WAIT starts.
struct ClipWindow {
    i64   start_us{}, end_us{}, length_us{};
    float fps{};
};
// Empty when the node is not a clip; refused when it carries part of a window.
Result<std::optional<ClipWindow>> clip_window(const NodeInstance&);
std::string timeline_symbol(NodeId);
std::string timeline_node_symbol(NodeId);
std::string float_literal(float);
void emit_curve_sampler(std::ostream&);
// The frame, then one sample per curve into the node local `n`, member(port) naming its member.
Status clip_samples(const NodeInstance&, const ClipWindow&, std::span<const ExpressionRoot* const> curves,
                    const std::function<std::string(std::string_view)>& member, std::vector<std::string>& lines);
void emit_clip_execute(std::ostream&);
void emit_clip_wrapper(std::ostream&, NodeId, const ClipWindow&);

// Channels later packets own. Each refuses, by name and count, until its packet emits it.
Status emit_expressions(const ScriptGraph&);       // S4: derived bindings, unlifted expression roots
Status emit_persist(const ScriptGraph&);           // S5: attachments

}  // namespace echo::script::detail

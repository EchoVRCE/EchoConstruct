#pragma once
// What a node-kind recognizer reads, and the ordered table that dispatches bodies to them. Each kind
// group lives in its own file in this directory and defines its `recognize_<kind>`; registry.cpp holds
// the order. A recognizer that returns false must leave `out` alone.

#include <echo/scripting/data_edges.hpp>
#include <echo/scripting/flow_facts.hpp>
#include <echo/scripting/lift_facts.hpp>
#include <echo/scripting/script_module.hpp>

#include <Zydis.h>

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace echo::script::flow {

struct Decoded {
    ZydisDecodedInstruction insn;
    ZydisDecodedOperand     ops[ZYDIS_MAX_OPERAND_COUNT];
    u32                     offset;   // from the start of the decoded bytes
};

std::vector<Decoded> decode(std::span<const u8> code);
u64  masked(u64 v, u16 bits);
bool is_imm(const ZydisDecodedOperand& op);
bool is_reg(const ZydisDecodedOperand& op);
int  gpr_index(ZydisRegister reg);   // rax..r15 as 0..15 at any width, -1 for anything else
// rax set to a constant, a return, then nothing but int3 padding.
std::optional<u64> returned_constant(std::span<const Decoded> code);

// codegen.cpp's EXECUTION_THREAD and EXECUTION_GRAPH layouts (224-byte thread, measured on 567 PDBs).
constexpr i64 kGraphDataDisp      = 0x68;   // graph->data
constexpr i64 kNeedsDelayInitDisp = 0xdb;   // thread->needsdelayinit, a bool

struct PlacedVariable {
    const DataVariable* var;
    i64                 within;   // disp - var->off
};

// Everything module-wide a recognizer may consult, built once per module.
class ModuleIndex {
public:
    explicit ModuleIndex(const ScriptModule& m);
    ModuleIndex(const ModuleIndex&) = delete;
    ModuleIndex& operator=(const ModuleIndex&) = delete;

    const ScriptModule& module;
    const DataEdgeLift  data_edges;    // lift_data_edges: the data-edge variable map
    const LiftFacts     const_facts;   // lift_constants: each constant with its ConstSite

    // Every symbol at an RVA, sorted; an identical-code-folded function carries several.
    std::span<const std::string_view> symbols_at(u32 rva) const;
    // The callee behind a function-pointer slot, by name: the PDB data symbols there.
    // Script DLLs have no import directory; their calls into the game go through bindings such as
    // `R15X::function__`, static pointers that setup_bindings fills.
    std::span<const std::string_view> slot_names(u32 slot_rva) const;
    std::span<const VariableWriteRow* const> variable_writes(std::string_view proc) const;
    std::span<const VariableEdgeRow* const>  variable_reads(std::string_view proc) const;
    // The constants whose storing instruction lies in [begin, end), by store RVA.
    std::span<const LiftedConstant* const> constants_stored_in(u32 begin, u32 end) const;
    // The EXECUTION_DATA member a graph-data displacement lands in, placed as data_edges places it.
    std::optional<PlacedVariable> data_variable_at(i64 disp) const;
    // True where save_graph writes ID for something other than an event's counter, as it does each shuffle's.
    bool saves(u64 id) const { return saved_ids_.contains(id); }

private:
    std::unordered_map<u32, std::vector<std::string_view>> symbols_at_;
    std::unordered_map<u32, std::vector<std::string_view>> slot_names_;
    std::unordered_map<std::string_view, std::vector<const VariableWriteRow*>> writes_;
    std::unordered_map<std::string_view, std::vector<const VariableEdgeRow*>>  reads_;
    std::vector<const LiftedConstant*> constants_by_store_;
    std::unordered_set<u64>            saved_ids_;          // the constants save_graph loads, the keys of event counters left out
    std::vector<const DataVariable*>   variables_by_off_;   // stable by offset: equal offsets keep data_edges order
};

// What a memory operand reaches through the thread: the thread itself, its graph, the graph's data
// (`thread->graph->data + disp`), or a base the chain does not resolve.
enum class ChainBase : u8 { Thread, Graph, Data, Rdata, Other };   // Rdata: `lea r, [rip + disp]`, the module's own image

struct ChainAccess {
    ChainBase           base{};
    i64                 disp{};
    u16                 width{};          // bytes
    bool                store{};          // written (a read-modify-write counts)
    std::size_t         at{};             // index into BodyCtx::code
    const DataVariable* var = nullptr;    // Data: the member the data-edge map places disp in
    i64                 within{};         // Data: disp - var->off
    bool                address{};        // a `lea` taking the operand's address, not an access
};

struct BodyCtx {
    const ModuleIndex&   index;
    std::string_view     fn;           // execute_node_<hex>
    u64                  node_id;
    u32                  rva;
    std::span<const u8>  bytes;        // the whole body, every byte decoded into `code`
    std::vector<Decoded> code;
    const std::string*   node_class;   // ScriptModule::node_classes() entry, or null
    // Win64: the thread arrives in rcx, and graph data is reached through it. data_edges has already
    // resolved those loads and stores to named variables: see variable_writes / variable_reads.
    static constexpr ZydisRegister thread_reg = ZYDIS_REGISTER_RCX;

    u32 rva_of(const Decoded& d) const { return rva + d.offset; }
    std::optional<u32> branch_target(const Decoded& d) const;              // direct call, jmp or jcc
    // Names at a call or jmp target; a `call [rip+slot]` gives the slot's (ModuleIndex::slot_names).
    std::span<const std::string_view> call_symbols(const Decoded& d) const;
    std::span<const VariableWriteRow* const> variable_writes() const { return index.variable_writes(fn); }
    std::span<const VariableEdgeRow* const>  variable_reads() const { return index.variable_reads(fn); }
    std::span<const LiftedConstant* const>   constants() const {
        return index.constants_stored_in(rva, rva + static_cast<u32>(bytes.size()));
    }
    // Every memory operand based on a register holding the thread, its graph or graph data, tracked from
    // rcx through `mov r, [thread]` and `mov r, [graph + 0x68]`, register copies and calls; plus every
    // operand on another non-frame base, as Other. In code order. `with_addresses` adds each address taken
    // of such an operand (`lea`, or `add` of a displacement to graph data), marked `address`.
    std::vector<ChainAccess> chain_accesses(bool with_addresses = false) const;
};

using RecognizeFn = bool (*)(const BodyCtx&, FlowNodeRow& out);

struct Recognizer {
    std::string_view kind;
    RecognizeFn      recognize;   // null: the kind has no recognizer yet, its bodies stay unrecognized
};

std::span<const Recognizer> recognizers();

// The node id a specialised start_thread stores itself, when MSVC dropped its id parameter.
std::optional<u64> specialised_entry(const ScriptModule&);
FlowNodes lift_nodes(const ModuleIndex&);
// event_handler's listeners and script_function_call's functions, with their residue (flow_tables.cpp).
void lift_tables(const ModuleIndex&, FlowFacts&);
// A call to actor_var_t::operator==, the test of a listener's actor-variable filter.
bool calls_actor_eq(std::span<const std::string_view> callee);

// The node buffer stored as a pool thread's function_complete_sentinel: the body calls a script function.
bool arms_call_sentinel(const BodyCtx&);

bool recognize_stub(const BodyCtx&, FlowNodeRow&);
std::optional<u64> stub_pin(const BodyCtx&);   // the pin a stub body returns, behind the dead name copy or not
bool folded_condition(const BodyCtx&);         // a stub that is a Branch on a constant condition
bool recognize_nodefn(const BodyCtx&, FlowNodeRow&);
bool recognize_toggle(const BodyCtx&, FlowNodeRow&);
bool recognize_limit(const BodyCtx&, FlowNodeRow&);
bool recognize_shuffle(const BodyCtx&, FlowNodeRow&);
bool single_exit_shuffle(const BodyCtx&);   // a shuffle of one output, compiled to `return 0`
// The N of a body that returns signed `thread->starttime % N` and reads nothing else, from runs on chosen
// start times; nullopt for any other body (one that mixes in the graph seed among them).
std::optional<u64> random_branch_count(const BodyCtx&);
// A Set Variable whose variable its symbol `name` input picks: `byname_count` variables of one kind,
// `byname_size` bytes each, set to `byname_value`; `name_param` when the name is read inline from the
// function's parameter block (toggle.cpp).
bool recognize_set_by_name(const BodyCtx&, FlowNodeRow&);
bool recognize_wait_event(const BodyCtx&, FlowNodeRow&);
bool recognize_join(const BodyCtx&, FlowNodeRow&);
bool recognize_cond_expr(const BodyCtx&, FlowNodeRow&);
// `expression_<id>_condition` for execute_node_<id>, when the module keeps it: the node is a Branch on it.
std::optional<std::string> own_condition_accessor(const BodyCtx&);
bool recognize_wait_until(const BodyCtx&, FlowNodeRow&);
// The end of a Wait Until whose inlined condition compares a value it read into its frame: from `from`
// a straight run to `ret` that loads, compares (`cmp; setcc al`, or `neg eax; sbb rax, rax` on a loaded
// value) and returns `pin` for one outcome and -1 for the other. Either sense is the condition.
bool compared_wait_tail(std::span<const Decoded> code, std::size_t from, u64 pin);
bool recognize_cond_var_cmp(const BodyCtx&, FlowNodeRow&);
bool recognize_cond_var(const BodyCtx&, FlowNodeRow&);
bool recognize_switch_var(const BodyCtx&, FlowNodeRow&);
bool recognize_switch_expr(const BodyCtx&, FlowNodeRow&);
bool recognize_random_branch(const BodyCtx&, FlowNodeRow&);
bool recognize_while(const BodyCtx&, FlowNodeRow&);
bool recognize_forloop(const BodyCtx&, FlowNodeRow&);
bool recognize_repeat(const BodyCtx&, FlowNodeRow&);
bool recognize_timed(const BodyCtx&, FlowNodeRow&);
bool recognize_funcall(const BodyCtx&, FlowNodeRow&);
// k when `callee` is execute_node_<id>'s own text argument accessor, `expression_<id>_params_<k>_stringvalue`:
// the only call whose returned text a function call may copy into its parameter block as a computed argument.
std::optional<std::size_t> own_text_argument_accessor(std::string_view body_fn, std::string_view callee);
bool recognize_function_output(const BodyCtx&, FlowNodeRow&);
bool recognize_spawn_wait(const BodyCtx&, FlowNodeRow&);
bool recognize_fork(const BodyCtx&, FlowNodeRow&);
// SPAWN_WAIT's `nodes` and `skip` lists, read from the frame its prologue fills (spawn_wait.cpp).
bool read_spawn_wait(const BodyCtx&, FlowNodeRow& out);
bool recognize_spawn(const BodyCtx&, FlowNodeRow&);
// What a body no recognizer claims does: its traits and the calls it makes, for the refusal text.
std::string body_profile(const BodyCtx&);
// A SPAWN body that calls another actor's script function: its `ext_*` fields (external_call.cpp).
bool read_external_call(const BodyCtx&, FlowNodeRow& out, std::string& why);
bool recognize_event_send(const BodyCtx&, FlowNodeRow&);
bool recognize_event_send_raw(const BodyCtx&, FlowNodeRow&);
bool recognize_event_send_inlined(const BodyCtx&, FlowNodeRow&);
bool recognize_varwrite_string(const BodyCtx&, FlowNodeRow&);
bool recognize_varwrite_di(const BodyCtx&, FlowNodeRow&);
bool recognize_varwrite(const BodyCtx&, FlowNodeRow&);
bool recognize_varwrite_delegate(const BodyCtx&, FlowNodeRow&);
bool recognize_bind_call(const BodyCtx&, FlowNodeRow&);
bool recognize_bind_inlined(const BodyCtx&, FlowNodeRow&);
bool recognize_expr_dep(const BodyCtx&, FlowNodeRow&);
// The body's first needsdelayinit read comes before the first expression it evaluates.
bool delayinit_before_expression(const BodyCtx&);

}  // namespace echo::script::flow

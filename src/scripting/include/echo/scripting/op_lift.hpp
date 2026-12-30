#pragma once
// The operator an `expression_<node>_<port>` body computes, lifted to a typed operator DAG: a port of
// recon/script_data_edges/oplift.py, whose committed ops/<asset>.json it reproduces. The body is
// executed symbolically path by path; a conditional branch on a symbolic flag forks and the two
// results join as `sel(cond, taken, fallthrough)`. A DAG is "<type>;<node>;..." in postorder (the
// output leaves it reads first, in pull order), each node a leaf (`port node_<hex> <member>`,
// `var <name>`, `fparam <t> <off>`, `f|i|q <bits>`, `s <hex bytes>`) or `<op> #k ...`.
#include <echo/scripting/helper_classes.hpp>
#include <echo/scripting/script_module.hpp>

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <unordered_set>
#include <vector>

namespace echo::script {

// Argument SLOT (3 is r9, then the stack slots) of the write_log call at RVA.
constexpr std::uint64_t log_argument_key(std::uint32_t rva, int slot) noexcept { return std::uint64_t{rva} << 8 | static_cast<std::uint64_t>(slot); }

struct OperatorLift {
    std::map<std::string, std::string>                        ops;          // proc -> DAG
    std::map<std::string, std::map<std::string, std::string>> vector_ops;   // proc -> float member -> DAG
    std::map<std::string, std::string>                        unlifted;     // proc (or proc|node|port) -> reason
    std::map<std::string, std::map<std::string, std::string>> inputs;       // proc -> "node_<hex>|member" -> DAG
    std::set<std::string>                                     single_lane_inputs;   // "node_<hex>|member" of each number that takes one lane of a vector output
    std::map<std::string, std::vector<std::string>>           order;        // node_<hex> -> its accessors' ports, in call order
    std::map<std::string, std::map<std::string, std::vector<std::string>>> input_orders;   // proc -> inlined node -> its inputs, in the order they run
    std::map<std::string, std::string>                        text_copies;  // unlifted proc -> the text variable it copies whole
    std::map<std::string, std::string>                        port_copies;  // unlifted proc -> the engine output it copies whole, a one-leaf DAG
    std::set<std::string>                                     divide_accounted_copies;     // port_copies whose every logging divide is in one of `inputs`
    std::set<std::string>                                     uncalled_argument_returns;   // unlifted procs returning their own argument, which no code reaches
    std::map<std::string, std::uint32_t>                      float_args;   // proc -> the float literal its inlining caller passes
    // proc -> log_argument_key of a value its engine steps' own log lines print -> DAG
    std::map<std::string, std::map<std::uint64_t, std::string>> log_arguments;
    // An out-of-line helper Execute lifted in place (helper_execute_nested): "<proc>|<CLASS>|<call's instruction index>" ->
    // why the nested lift refused and fell back, empty when every path through the call lifted.
    std::map<std::string, std::string>                        helper_calls;
    int helper_memo_hits = 0;      // nested runs answered from the memo
    int unpooled_rip_texts = 0;    // top-level text reads from the image at an address no constant-pool symbol names
};

// "CLASS|member" of each input a shipped Get answers: NodeCatalog::expression_inputs()
using ExpressionInputs = std::unordered_set<std::string>;
OperatorLift lift_operators(const ScriptModule&, const ExpressionInputs&);

// One class's Execute lifted standalone, its members holding leaves `m <member>` (HELPER_CLASS_DESIGN 4.3.4).
struct HelperExecuteLift {
    std::string                                       cls;
    std::int64_t                                      struct_size = 0;
    std::string                                       why;      // empty: lifted
    std::vector<std::pair<std::int64_t, std::string>> writes;   // offset from self -> member, the written set
    std::set<std::int64_t>                            home;     // home-window stores, as offsets from the entry rsp
};
// Every class whose Execute the module carries, sorted by class.
std::vector<HelperExecuteLift> lift_helper_executes(const ScriptModule&);

// `--helper-exec`'s structure column on one module carrying the row's class (HELPER_CLASS_DESIGN 4.6.4b): the module's
// Execute lifted standalone, the row's steps evaluated into the same hash-consed values over the same member leaves.
struct HelperStructure {
    HelperVerdictKind        verdict = HelperVerdictKind::NotRun;
    std::string              why;         // the first differing member, or why the standalone lift refused
    std::vector<std::string> writes;      // members the lifted body stores
    // RA5e, kept in memory only: integer literals of the lifted values, float literals by their bits, and every
    // immediate and 4- or 8-byte RIP-relative load inside the body's own instruction range
    std::set<std::uint64_t>  constants;
};
HelperStructure check_helper_structure(const ScriptModule&, const HelperClass& row);
// RA5e's harvest over a body with no module behind it (a synthetic body): every non-branch immediate and its low dword.
// The 8-byte slots a body branches through with `call/jmp [rip+slot]`, directly or through a one-instruction thunk outside it.
std::vector<std::uint32_t> body_import_slots(const ScriptModule&, const std::string& proc);
void harvest_code_constants(std::span<const std::uint8_t> code, std::uint32_t rva, std::set<std::uint64_t>& out);

// The coverage check's fallback to H2's execution check, for one helper output the differential does not observe
// ("<proc>|<CLASS>...|<site>|<offset>", as g_helper_outputs keys it): empty when the sealed ledger holds an exec and
// structure Pass at the table row's current key for every class the site names, else why the output stays unproven.
std::string helper_output_ledger_refusal(const std::string& output, const HelperTable&, const HelperLedger&);

namespace detail {
inline bool g_mutant_harvest_nothing = false;        // must-fail: the body-constant harvest returns nothing
inline bool g_mutant_helper_home_refused = false;    // must-fail: a store in the callee's home window refuses (the revision-3 rule)
inline bool g_mutant_helper_home_in_w = false;       // must-fail: home-window slots stay in the written set
inline bool g_mutant_helper_no_home_erase = false;   // must-fail: the caller keeps its home-window slots over the call
inline bool g_mutant_helper_drop_outside = false;    // must-fail: a store outside the members and scratch is dropped, not refused
inline bool g_mutant_helper_memo_absolute = false;   // must-fail: the memo has no self_off and the run's stores are absolute
inline bool g_mutant_helper_no_rebase = false;       // must-fail: the write-back skips the rebase by self_off
inline bool g_mutant_helper_memo_class_only = false; // must-fail: the memo is keyed on the class alone
inline bool g_mutant_helper_guard_lost = false;      // must-fail: the nesting guard is not passed into the nested lifter
inline bool g_mutant_helper_outputs_only = false;    // must-fail: the write-back keeps only the members g_helper_output_members names
inline bool g_mutant_helper_visible_writes = false;  // must-fail: the clobber scan sees only the visible operands' writes
inline bool g_mutant_helper_keep_unslotted = false;  // must-fail: a write to a register with no slot is skipped, not refused
// The register slots (0-15 the GPRs, 16-31 xmm0-15) a function body [rva, end) writes, hidden operands included, and in
// `callees` the targets of its direct calls and jumps out of the body. nullopt for a body that writes a register outside
// the slots or branches anywhere else, so a caller never keeps a value over a write it could not see.
std::optional<std::uint32_t> body_register_writes(std::span<const std::uint8_t> code, std::uint32_t rva, std::uint32_t end,
                                                  std::vector<std::uint32_t>& callees);
inline std::set<std::string> g_helper_output_members;   // "<CLASS>.<member>" that MODULE_CLASS_PORTS flags as outputs, for that mutant
// The oracle's coverage check of nested helper bodies: each top-level output a lift writes back, "<site>|<offset from
// self>" -> why it cannot be perturbed (empty: it can), and the output (or "*", every one) the next lift perturbs.
// The outputs are those of this thread's lifts: several scripts are lifted at once.
inline thread_local std::map<std::string, std::string> g_helper_outputs;
inline std::string                        g_helper_perturb;
inline bool g_mutant_helper_zero_perturbable = false;     // must-fail: a constant-0 integer output counts as perturbable
inline bool g_mutant_helper_ledger_any_verdict = false;   // must-fail: any ledger verdict at the row's key proves an output
// "erased" when a caller's home-window slot reads unknown after a call's write-back, else "kept" (the ABI rule, RB1).
std::string probe_home_window_erase(const ScriptModule&);
inline bool g_mutant_divide_any_dividend = false;         // must-fail: an idiv lifts whatever edx holds
inline bool g_mutant_real4_step_as_real3 = false;         // must-fail: a four-lane step to target is stepped over three lanes
inline bool g_mutant_port_copy_claims_any_leaf = false;   // must-fail: a copied variable is recorded as a port copy too
inline bool g_mutant_vector_lane_next = false;            // must-fail: a vector lane the lift follows reads the next lane
inline bool g_mutant_store_full_xmm = false;              // must-fail: movsd / movq into memory store all 16 bytes again, a float too
inline std::string g_planted_accessor_caller;             // must-fail: this accessor gains one more call site in the module
}

}  // namespace echo::script

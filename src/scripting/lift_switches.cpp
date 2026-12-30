#include <echo/scripting/lift_switches.hpp>

#include "flow_kinds/recognizer.hpp"

#include <algorithm>
#include <atomic>
#include <memory>

namespace echo::script {
namespace {

constexpr std::string_view kRuleSwitches[] = {
    "op_or_all_ones",       // op_lift: MSVC's `or r, -1` lifts as the constant -1
    "op_text_compare",      // op_lift: MSVC's inline text compare loop lifts as scmp / sicmp
    "op_real_round",        // op_lift: an out-of-line REALROUND Execute on a frame copy lifts as fround
    "op_real4_lerp",        // op_lift: an in-module REAL4LERP Execute lifts as a flerp per lane
    "op_engine_ctor",       // op_lift: an engine node's out-of-line constructor on its frame copy leaves its inputs to the body's later stores
    "op_radmath_calls",     // op_lift: a call to the module's static NRadMath Sin / InvSqrt / InvCos / InvTan lifts as fsin / finvsqrt / facos / fatan
    "op_real3_normalized",  // op_lift: a call to the module's static real3_t::Normalized lifts as its float ops
    "op_real3_step_to_target",  // op_lift: a call to the module's NRadMath::StepToTarget<float, real3_t> lifts as its float ops
    "op_branch_merge",      // op_lift: a forward branch whose arms write only registers merges at its join as selects
    "op_select_low_byte",   // op_lift: a byte register read from a select of constants is the select of their low bytes
    "op_low_byte_merge",    // op_lift: branch arms that write a register's low byte as a flag merge as one low-byte select
    "op_actor_result",      // op_lift: an actor_var_t port's accessor lifts its hidden-buffer fields as one `actor` op
    "op_actor_input_param", // op_lift: an actor input the body copies word by word from the calling function's actor parameter is that parameter
    "import_actor_input_fparam", // import: an engine node's actor input copied from the calling function's actor parameter
    "op_convert_low_lane",  // op_lift: truncation of an xmm register into a 32-bit register converts its low lane, a lane-packed value too; rounding reads that lane but still produces nothing
    "op_actor_output_copy", // op_lift: an accessor copying an engine actor output out whole is a plain copy, its engine inputs kept
    "ext_actor_fparam",     // SPAWN: an external call's actor is the enclosing function's actor parameter
    "op_actor_param_copy",  // an actor accessor returns the enclosing function's actor parameter, copied word by word
    "ext_actor_node_var",   // SPAWN: an external call's actor is a named node whose id is read from an 8-byte variable
    "ext_param_vector_var", // SPAWN: an external call passes a real2, real3 or real4 variable whole, copied lane by lane
    "ext_arg_inlined_output", // SPAWN: an external call's real3 argument is another node's inlined output, x, y and z
    "ext_vector_accessor",    // SPAWN: an external call's vector argument is what the node's own accessor computes, called or inlined
    "ext_vector_constant",    // SPAWN: an external call's vector argument is constant floats laid end to end
    "ext_actor_node_fparam",  // SPAWN: an external call's actor is a named node whose id is a parameter of the enclosing function
    "ext_trace",              // SPAWN: an external call's body may write its node's trace first
    "separate_divides",       // stock_lift: a Call Function's vector argument whose components each run a division they have in common (off: refused)
    "ext_arg_inlined_actor",  // SPAWN: an external call's actor argument is another node's actor output, its evaluation inlined and copied whole
    "lane_scalar_variable", // data_edges: a vector member whose lanes mix a number variable with literals binds lane by lane
    "lane_vector_component", // data_edges: a vector member whose lanes are not one vector variable copied lane for lane binds each lane, a vector variable's lane included (off: it binds whole)
    "uncalled_argument_return", // op_lift + stock_lift: an accessor returning its own argument that no code reaches is the input's literal, not a root
    "op_frame_table_index", // op_lift: a bounds-checked index into a table on the frame lifts as a select of its slots
    "op_asset_element",         // op_lift: an accessor returning an asset element returns its four ids, and a variable's are read one by one
    "codegen_asset_element_whole",   // codegen: an asset element's four ids wired from one engine node are one accessor (off: one each)
    "ext_output_sub_address",   // SPAWN: a call output read back into the variable at 80h, whose address is a `sub reg, -80h`
    "ext_symbol_output",       // SPAWN/EXPR_DEP: an external call's argument is the symbol output of an engine node evaluated in place
    "op_actor_from_actor_id",  // op_lift: an accessor returning no actor but another actor's id is Actor from Id of that actor's id
    "pool_widest_value",    // stock_lift: a number and a vector at one address of the constant table share a cell as wide as the vector (off: the first read sets it)
    "op_expression_call",   // op_lift: a call to another port's expression accessor lifts the callee's value in place
    "expr_trace_computed",  // op_lift: a log line of an accessor's engine step keeps the texts and numbers the accessor computes for it
    "expr_node_trace",      // data_edges: an accessor's write_log trace is carried to the engine node that ran last before it
    "log_level_lea",        // data_edges: a log level that `lea` derives from a register holding a constant is a constant (off: unknown)
    "literal_over_closure",  // assemble: a literal stored over a lambda's closure belongs to a temporary that reuses its slot (off: refused)
    "data_slot_text_loop",       // data_edges: a loop over single bytes at a shared frame slot names the node with a text there, not one with an actor (off: unknown)
    "data_slot_inline_execute",   // data_edges: a node's own Execute compiled into the module says which node holds a shared frame slot (off: unknown)
    "import_external_actor_variable",   // import: an external call's actor accessor that names the symbol variable the call reads is that read (off: refused)
    "op_inline_execute",    // op_lift: a node's own Execute compiled into the module fills it in place, its members read back after are its outputs
    "op_lambda_call",       // op_lift: a call to a lambda the module defines is walked in place on the caller's frame
    "op_expression_tail_jump", // op_lift, data_edges: an accessor that tail-jumps into another port's accessor lifts as that call
    "op_unpadded_last_instruction", // op_lift, data_edges: stripping a body's padding keeps a last instruction ending in 00
    "write_through_drops_own_root", // stock_lift: a value copied from another accessor replaces own value's tail-jump root
    "merged_engine_inputs", // op_lift: an engine input set differently on two paths selects by their condition
    "op_text_bytes_input",  // op_lift: a text input whose bytes the body stored one by one is that text
    "op_text_bytes_not_output",  // op_lift: a zeroed text at a member the class publishes as an output is no input
    "op_substring_call",   // op_lift: NRadString::SubString into an empty frame text is ssub
    "op_port_lane_copy",   // op_lift: a plain copy of one lane of an engine vector output is lifted as a root
    "op_constant_result_pulls",   // op_lift: a body that evaluates engine nodes but returns a constant is refused
    "vector_var_leading_lanes", // import, codegen: a vector variable into an input with fewer component lanes gives its leading lanes
    "unbound_node_class",   // import: a node class the PDBs declare and no DLL binds (INCLUDENODE) imports as that node
    "op_vector_lane_order",   // op_lift: a vector body's per-lane accessors are ordered by the body's engine pulls
    "inlined_into_inputs",  // stock_lift: a plain-copy body's other nodes went whole into its engine inputs
    "input_op_over_edge",   // stock_lift: an operator lifted into an engine input replaces a data edge into it
    "input_op_over_accessor_root", // stock_lift: that operator replaces a root at the accessor it was inlined into
    "op_word_register",     // op_lift: a 16-bit register reads as a constant's low half
    "op_pack_select",       // op_lift: a cmov between two packed vectors selects lane by lane
    "op_pack_select_constant", // op_lift: one of them may be a real2 stored as two immediate dwords (off: unknown value)
    "op_select_engine_condition",  // op_lift: a select whose arms agree keeps a condition that reads engine nodes
    "op_graph_shutting_down", // op_lift: the graph's own shutting-down flag is a value (off: unknown)
    "op_text_length_kept_three", // op_lift: the text length loop's 3 may be kept in a register
    "saved_id_width",       // SHUFFLE: an id save_graph loads as a 32-bit immediate is read at that width
    "op_probe_past_test_line", // op_lift: past a delayed-init test the caller's constants still reach the accessor they are passed to
    "op_probe_past_output", // op_lift: nor does an engine output pulled into a frame place without a name end the walk to that accessor
    "inlined_vector_accessor_parts", // stock_lift: a vector accessor run inside its node's body gives the input its computed parts
    "codegen_vector_shared_divide",  // codegen: parts of a vector that share a logging divide share one accessor
    "op_step_flags", "op_step_zero_extended",      // op_lift: inc and dec set the zero, sign and overflow flags of a compare with -1 or 1
    "op_helper_closing_zero", // op_lift: the zero that ends a helper's constant text is perturbed by a text one character longer
    "funcall_computed_actor_unbound", // FUNCALL: an actor argument the inlined accessor makes from a node id, its first qword a constant
    "codegen_vector_divide_first", // codegen: a vector accessor's logged divide ahead of its one engine node stays ahead of it
    "expr_actor_input_nodeid", // codegen: an engine value's actor input rebuilt from an actor variable's node id
    "tables_full_start_written",     // flow tables: a function that starts elsewhere once its limit runs is written, not refused
    "codegen_saved_in_stock_order",  // codegen: with such a function the save lists the variables in stock's order
    "op_neg_flags",         // op_lift: neg sets the flags of `0 - x` (CF is x != 0)
    "op_sbb_borrow",        // op_lift: `sbb r, r` is the borrow as an all-ones mask
    "op_const_flag",        // op_lift: an accessor returning a constant flag lifts as a root
    "op_divide_tail",       // op_lift: a guarded real divide whose log arm returns through a copy of the join
    "op_divide_hoisted_dividend", // op_lift: a guarded real divide whose dividend load repeats after the log call
    "op_divide_out_of_line",  // op_lift: a guarded real divide whose log block sits after the ret
    "op_divide_reload_chain", // op_lift: a repeated load reading the load before it; both keep their registers
    "op_divide_proven_nonzero",  // op_lift: a real divide under a fork that proves its divisor nonzero is a plain fdiv
    "op_divide_arm_guard",    // op_lift: a logging real divide on one arm of a branch divides by 1 off that arm (off: it refuses)
    "op_divide_arm_refusal",  // op_lift: a logging real divide on one arm of a branch refuses (off: it lifts and logs on both)
    "cond_expr_ordered_test",  // COND_EXPR: an inlined condition that orders one variable against zero
    "op_vector_variable_read", // op_lift: a load inside a float-vector variable reads one component
    "op_vector_param_lanes",   // op_lift: a parameter dword or qword copied into a float vector's lanes is its float lanes
    "funcall_param_text",   // FUNCALL: a text literal byte-copied into the callee's parameter block
    "funcall_text_order",   // FUNCALL: two or more texts whose accessors the body inlined run in the order their copies stand
    "funcall_text_inlined", // FUNCALL: a text the inlined params accessor left in the frame, copied into a parameter
    "funcall_unread_text",  // FUNCALL: a call writing a text parameter by code the argument scan does not read refuses
    "import_call_actor_wire", // import: a Call Function's actor argument computed by an operator chain is a wire
    "import_text_chain",    // import: a text Set Variable fed by a text operator chain
    "import_scalar_splat",  // import: a number variable bound to a whole vector input fills every component
    "import_member_path_lane",   // import: a lifted member path with a dotted lane (`effectparams_0_real3value.x`) finds its catalogue port
    "import_vector_lanes",       // import: a real2/real3/real4 variable bound to a whole vector input of its width, lane by lane
    "import_vector_default", // import: a real2/real3/real4 variable's pooled default becomes its starting lanes
    "import_listener_actor_const",  // import: a listener filtered on a level actor shows as On Event's actor
    "import_listener_component_var",  // import: a listener filtered on a component variable reads it onto On Event's component
    "import_vector_components",     // import: a vector Set Variable takes each component as its own float input
    "inlined_vector_operands",  // stock lift: a body lifted per vector member counts as a lifted operator there
    "inlined_operand_edges",    // stock lift: data edges into a node compiled whole into lifted operators
    "inlined_input_order",      // stock lift: an inlined node's inputs ordered as its reader evaluates them
    "funcall_computed_arg", // FUNCALL: an argument the call node's own params accessor computes
    "funcall_output_copy_refused", // FUNCALL: a call that stores into script state (its output copied back) refuses
    "funcall_output_copy",  // FUNCALL: a call that copies its output into a variable once it returns carries the copy
    "call_output_store",    // apply, codegen, import, export: a call output stored by a Set Variable right after the call
    "import_call_listener", // import: a Call Function that is a listener entry leaves listen.actor to its On Event
    "import_send_listener", // import: a Send Event that is a listener entry leaves listen.actor to its On Event
    "import_several_listeners",  // import: a node that starts several listeners' threads shows one On Event per listener
    "funcall_actor_arg",    // FUNCALL: a whole actor variable stored into a parameter as three qwords
    "funcall_fparam_lanes",  // apply: a vector argument forwarded lane by lane from the caller's own parameter block
    "funcall_computed_lanes",  // FUNCALL: a vector argument the call node's params accessor computes lane by lane
    "funcall_vector_lanes",    // FUNCALL: a whole vector variable copied into a parameter lane by lane
    "funcall_constant_bytes",  // FUNCALL: constant stores that split parameters (a zero real3 as a qword and a dword)
    "fork_counted_lea",     // FORK: a counted fork whose pass count is `lea B, [R + d]` over the constant first pin
    "fork_call_data_copy",  // FORK: inside a script function, the fork's copy of thread->functioncalldata into the new thread
    "tracker_stack_alias",  // flow kinds: a copy of rsp addresses the frame, not a pool thread
    "forloop_count_copy",   // FOR LOOP: the bound compared through a register copy of the count accessor's result
    "funcall_text_counter_init",  // FUNCALL: the text copy's counter zeroed between `mov p, d` and `sub p, s`
    "funcall_text_copy_nops",  // FUNCALL: the text copy matcher steps over alignment nops before the loop head
    "funcall_text_zero_reg",   // FUNCALL: the text copy terminator may store a register that is still zero
    "funcall_unread_text_refused", // FUNCALL: an indexed store into the parameter block that no argument shape reads refuses
    "stub_name_copy",       // STUB: the dead node-name copy ahead of `return <pin>;`
    "cond_expr_folded",     // COND_EXPR: a Branch whose condition accessor folded to a constant returns that constant's pin
    "varwrite_name_copy",   // VARWRITE: the dead node-name copy loop ahead of the first graph-data access
    "delayinit_early_past_calls",  // Bind: the early delayed-init yield may follow calls that evaluate no expression
    "delayinit_through_lambda",  // Bind/EXPR_DEP: a module lambda that calls an expression counts as one for the early yield
    "bind_port_named_expression",  // Bind: a port setter named `<port>expression_func` is not an expression accessor
    "entry_init_run",              // header: an init_run that only starts threads is read as Run entries
    "expr_dep_early_yield",     // EXPR_DEP: a body that yields before its first expression yields there in the recompile too
    "write_through_other_accessor",  // stock lift: a Set Variable calling another node's accessor takes what feeds that input
    "import_unfed_write_refused",    // import: a Set Variable writing an expression nothing feeds is refused, not zero-filled
    "import_assetelement_default",   // import: an asset element variable keeps its table default as its starting value (off: carried raw)
    "import_real2_table_store",      // import: a Set Variable copying a real2 from the constant table holds it as a 2D vector literal
    "import_realn_table_store",      // import: a Set Variable storing a constant real3/real4 holds one float literal per component
    "import_actor_const_store",      // import: a Set Variable storing the no-actor pattern and a node id holds that actor as its literal
    "export_actor_const_store",      // lower: a Set Variable with an actor literal stores the no-actor pattern and the actor's node id
    "function_output_expression_write",  // FUNCTION_OUTPUT: a Set Variable in a function whose value is its own computed accessor
    "vector_lanes_one_yield",   // codegen: a vector port's lane accessors run back to back and test the delayed init once
    "set_variable_vector_order",   // codegen: a set-variable's vector accessor evaluates shared engine nodes in the order its components' stock bodies settle
    "inline_input_no_yield",    // codegen: an input read straight from a variable or function parameter takes no delayed-init yield
    "forloop_exact_bound",      // codegen: a for loop runs exactly its count (off: count + 1, the bound mutant)
    "shuffle_reshuffle",        // codegen: a reshuffling shuffle reshuffles when it wraps (off: it only starts over)
    "random_exact_count",       // codegen: a random draws from exactly its exits (off: count + 1, the bound mutant)
    "random_draw_condition_branch",  // RANDOM_BRANCH: a seeded draw whose node keeps its condition accessor is a Branch on it (COND_EXPR)
    "set_by_name_every_variable",  // codegen: a set-by-name keys every variable of its kind (off: the last is dropped)
    "codegen_exit_folded_input",   // codegen: an input wired into an exit keeps its accessor, which the exit's body never calls (off: refused)
    "codegen_unemitted_kind",      // codegen: a body the flow lift classified but did not read refuses as UNEMITTED_KIND (off: NO_SCHEMA)
    "wait_until_inlined",       // WAIT_UNTIL: a Wait Until whose condition accessor MSVC inlined into the body
    "wait_until_copy_before_jump",  // WAIT_UNTIL: a register copy between the end-time compare and its jump
    "wait_until_call_free",     // WAIT_UNTIL: an inlined condition accessor that calls nothing (reads variables only)
    "inlined_value_drops_arm_constant",  // stock lift: an inlined value accessor's constant arm is not a second write
    "inlined_value_drops_arm_table_constant",  // stock lift: nor is an arm whose constant comes from the image's tables
    "inlined_value_mixed_lanes",         // stock lift: a vector set from a constant or computed lane and a copied one is its value accessor inlined (off: a whole copy)
    "chain_frame_pointer",  // flow kinds: an access through a copy or cmov of a frame address is not script state
    "scalar_function_output",  // EXPR_DEP, FUNCTION_OUTPUT: a number, flag or symbol output stored from a computed value
    "function_output_literal_no_yield",  // FUNCTION_OUTPUT: an output set to a constant takes no delayed-init yield
    "function_output_vector",  // FUNCTION_OUTPUT: a real2/3/4 output stored lane by lane (lift, apply, codegen, import)
    "op_select_const_fold",    // op_lift: a qword select of two constants offset by a constant folds into the select
    "switch_value_copy",       // SWITCH: the switched value lives on in a copy when its first register is reused
    "switch_inlined_frame",    // SWITCH: an inlined condition accessor whose frame slots the body lays out its own way
    "switch_inlined_reads",    // SWITCH: an inlined condition accessor's own variable reads belong to the accessor
    "listener_inlined_gate",   // listeners: a `shouldexecute` gate MSVC inlined into event_handler is that accessor's node
    "inlined_send_actor_filter",   // EVENT_SEND_INLINED: a started listener's actor-variable filter, on the event the body built
    "listener_inlined_actor_eq",   // listeners: an actor-variable filter whose actor_var_t::operator== MSVC inlined field by field
    "listener_inlined_bool_gate",  // listeners: such an inlined gate that tests its expression's bool output itself
    "listener_gate_by_delegate_owner",  // listeners: of identical inlined gate accessors, the one of the On Event owning the counter
    "listener_flag_gate",          // listeners: a gate accessor returning a flag variable, inlined as that flag's test, is that accessor's node
    "listener_specialised_start",  // listeners: a specialised start_thread starts its one node whatever rdx holds
    "listener_component_expression",         // listeners: `event->component == output` of an inlined expression is the node's `component` accessor
    "import_listener_component_expression",  // import/export: that accessor is a wire into On Event's component
    "listener_actor_expression",             // listeners: `event->actor == output` of an inlined expression is the node's `actor` accessor
    "import_listener_actor_expression",      // import/export: that accessor is a wire into On Event's actor
    "listener_call_registers",     // listeners: a called gate that never writes r8 to r11 leaves them as they are (off: every call loses them)
    "listener_flag_gates",         // listeners: a gate accessor returning "none of these flags", inlined as each flag's test, is that accessor's node
    "import_gate_variable_read",   // import/export: a gate accessor returning one flag variable is that variable's read on 'shouldexecute'
    "import_write_value_read", // import: a Set Variable whose value accessor copies a variable reads it on `value`
    "import_output_from_variable", // import: a Set Function Output copied from a variable takes its type and reads it on `value`
    "inline_clock_input_no_yield", // codegen: an input computed only from the graph seed, clocks and constants takes no delayed-init yield
    "expr_dep_yield_after_inputs", // flow facts: an EXPR_DEP bound node testing needsdelayinit after its last accessor yields before it runs
    "data_writes_reach_last_use", // data lift: a write into a node's block after its last call is not its input
    "data_call_keeps_unwritten_regs", // data lift: a direct call to a module leaf keeps the volatile registers it never writes
    "data_inline_execute", // data lift: a node's members read back after its in-module Execute are its outputs
    "data_ctor_text_copy", // data lift: a text member the body never writes holds the read-only text its constructor copies in
    "data_store_const_width", // data lift: a constant stored narrower than its register, or across variables, is the bytes each variable gets
    "lane_curve",             // data lift: a timeline curve may feed one lane of a vector input
    "data_store_const_lanes", // data lift: the same immediate stored into two lanes of one value is two writes, each at its lane
    "data_slot_leading_setup", // data lift: accesses to a shared node slot before its first construction are that node's own
    "import_switch_condition_root",  // import: a switch's computed `condition` feeds the Switch's `value`
    "op_caller_text_arg",      // op_lift: an expression's text argument holds the constant text its caller copies in
    "import_function_entry_by_start",  // import: an unrouted-into FLOW_EXIT whose default exit leads to a function's start is its entry
    "import_on_event_gated_tail",      // import: an On Event's trailing listeners gated by another On Event's exit move to that On Event
    "switch_inlined_parameter",        // SWITCH: an inlined condition accessor that only reads a function parameter
    "import_switch_value_fparam",      // import: a Switch keyed on the calling function's symbol parameter
    "function_output_actor_parameter", // FUNCTION_OUTPUT: an actor variable set from an actor parameter, stock's nodeid and -1 index words
    "function_output_reaching_type",   // FUNCTION_OUTPUT: a constant output takes the type of the functions whose start reaches it (off: every function must agree)
    "set_variable_actor_nodeid",       // Set Variable: an actor variable set from an engine expression's node id, with -1 index words
    "import_set_variable_wire",        // import: a Set Variable whose accessor only copies an engine expression's output is wired from it
    "op_sign_of_difference",   // op_lift: js/sets/cmovs after cmp or sub is the sign of the difference
    "external_constant_accessor",  // apply: an external call's constant argument drops its params accessor's dead constant roots
    "inlined_next_node",       // WHILE/FORLOOP: next_node(current, 0) inlined as a compare tree on the current node id
    "next_tree_hoisted_ids",   // WHILE/FORLOOP: that tree compares against node ids held in registers loaded before the loop
    "repeat_inlined_next",     // REPEAT: next_node(current, 0) inlined as a compare tree whose arms each store the forked slot's node
    "data_slot_anchored_not_eliminated",  // data lift: a shared-slot node with accesses in another node's segment does not take a blank one
    "data_slot_setup_after_last_use",     // data lift: shared-slot accesses after a node's last own access and before the next construction are the next node's setup
    "op_realdiv_in_body_order",           // op_lift + codegen: a logging realdiv keeps its place among the engine pulls in body order
    "op_lift_uncarried_trace_refused", // stock_lift: an operator-lifted accessor whose write_log trace the data lift cannot carry roots as a logging copy (off: the trace is dropped)
    "accessor_trace_own_execute",      // stock_lift: a node's execute running its own input's accessor in place keeps that accessor's opening trace (off: refused)
    "accessor_trace_tail_jump",        // stock_lift: an accessor that tail-jumps into one with an opening trace feeds that trace's inputs too (off: its inputs are left out)
    "accessor_variable_trace",         // data lift + codegen: a trace's int argument from an unsigned variable narrower than its slot is read at its width, and a trace an accessor opens with is written first in each accessor of the inputs it computes (off: both refuse)
    "node_trace_emitted",              // codegen: a node's lifted write_log trace is emitted (off: each node loses its last call)
    "import_listener_actor",           // import: each listener of an On Event keeps its own actor filter on `actor.<k>`
    "import_on_event_mixed_listeners", // import: an On Event keeps its own listeners when gated ones come before or between them
    "import_external_flag_arg",        // import: an external call's computed argument on a `params_<k>_flagvalue` input keeps that input (`.flag`)
    "import_external_arg_chain",       // import: an operator chain computing an external call's argument becomes operator nodes wired to it
    "vector_root_over_derived",        // lift: a vector body lifted per lane roots at its components, not as a derived binding
    "import_external_arg_read",        // import: a variable an external call's own accessor reads becomes the argument's read, marked `.accessor`
    "switch_indexed_accessor",         // SWITCH: an inlined accessor that picks a table constant by a data int, its bound sent to the default
    "switch_indexed_parameter",        // SWITCH: that pick keyed on the calling function's int parameter instead
    "switch_inlined_name_loop",        // SWITCH: an inlined condition accessor matched past each one's own dead node-name loop
    "chain_nop_operand",               // data chain: a multi-byte nop's memory operand is no access of script state
    "op_text_length",                  // op_lift: MSVC's inline UTF-8 character count of a text lifts as slen
    "copied_output_reads_node",        // stock lift: a node whose output an accessor copies whole keeps its input edges
    "codegen_accessor_defined",        // codegen: a module calling an accessor no planner emitted is refused, not compiled
    "codegen_variable_write_accessor", // codegen: the accessor a set-variable's write calls is emitted
    "codegen_flag_byte",               // codegen: a flag value keeps its byte; off, it is declared bool and collapses to 0 or 1
    "op_expression_text_call",         // op_lift: a call to a text accessor lifts the callee's text into the caller's buffer
    "op_expression_call_inputs",       // op_lift: a called accessor that sets engine inputs lifts in place, its inputs left to its own lift
    "op_text_compare_tail_copies",     // op_lift: a text compare whose arms each run their own copy of the join's tail
    "op_thread_member_input",          // op_lift: an engine input holding a thread member (a For Loop's iteratorcount) roots there
    "codegen_empty_text",              // codegen: an operator root's `s` with no bytes is the empty text
    "codegen_variable_delegate",       // codegen: a set-variable starts its variable's change listener (off: the store alone)
    "op_actor_field",                  // op_lift: a compare reads an actor variable's gamespace, a zero-extending load its idx word
    "op_actor_words",                  // op_lift: an actor's words at +10 and +12 and its nodeid compare as fields, a 16-byte copy of it stays its chunk
    "op_dead_register_merge",          // op_lift: branch arms merge when a register they leave unselectable is dead at the join
    "op_xmm_lane0_merge",              // op_lift: a body past the path cap walks again, xmm arms (vector against float) merged as a lane-0 select
    "op_byte_bool_select",             // op_lift: a select of 0/1 constants is a flag where a low byte reads it
    "op_elapsed_time",                 // op_lift: a thread's game-time stamp read whole, and a qword subtract of two clocks
    "op_register_sign_mask",           // op_lift: an andps/xorps sign mask held in a register is fabs/fneg like a memory one
    "op_accessor_float_arg",           // op_lift: a scalar accessor's float argument in xmm1 is a leaf (the input's literal)
    "op_accessor_symbol_arg",          // op_lift: a scalar accessor's 64-bit argument in rdx is a leaf (the input's literal)
    "op_vector_input_mixed_parts",     // op_lift: a vector input whose first lane is an output's and another lane is not is filled part by part
    "op_caller_float_input",           // op_lift: the constant an accessor's caller passes it, stored whole into an engine input, is that input's literal
    "op_accessor_float_arg_input",     // op_lift: an accessor's float argument stored whole into an engine input is recorded, as qarg 1 is
    "op_inlined_caller_float_arg",     // op_lift + stock_lift: an execute body that inlines its accessor gives its float argument the literal it loads into the engine input
    "op_caller_float_arg",             // op_lift: that float argument is the constant its caller's straight line loads
    "lift_accessor_argument_literal",  // stock_lift: a class node's input keeps the literal its accessor reads as its float argument
    "op_const_store_remainder",        // op_lift: a store over part of a constant keeps the constant's other bytes
    "codegen_vector_lane_write",       // codegen: a constant store into one lane of a vector variable is emitted at its width
    "op_text_constant_copy",           // op_lift: a plain copy of a text constant lifts as a root
    "root_variable_copy",              // stock lift: a node input's accessor that returns one variable unchanged is a variable read
    "root_called_text_copy",           // stock lift: a text variable's copy that a step's accessor returns roots as that copy (off: a variable wire, which a text port ignores)
    "root_text_variable_copy",         // stock lift: an accessor the operator lift saw copy one text variable whole roots as that copy
    "codegen_text_root_into_text_port", // codegen: a text operator root into a text port passes a bounded copy of its result
    "graph_orphan_expression",         // graph: an expression nothing reads is never asked for its inputs, so unset ones pass
    "import_nobody_inputs",            // import: a bodiless node's wires and reads are held on its Pass Through (off: dropped)
    "spawn_wait_bodiless_step",        // flow: a Play Timeline step nothing else names is a body-less step whose thread ends (off: refused)
    "wait_event_actor_filter",         // flow: a wait-for-event resume behind a listener's actor test filters on that actor (off: refused)
    "timeline_clip_store",    // timeline clips: a clip that sets a variable, its store inlined in the wrapper (off: refused)
    "timeline_clip_uncarried_refuses", // stock_lift: a clip the lift cannot carry refuses the lift (off: its node stays Raw, compiled without the clip)
    "graph_vector_arg_components",     // graph: a call's constant vector argument shows one editable port per component (off: hidden)
    "import_nobody_listener",          // import: a bodiless listener entry leaves listen.actor to its On Event (off: the Pass Through holds it too)
    "import_raw_name_source",          // import: a variable-name node wired into a Raw node is carried raw with it (off: the wire dangles)
    "import_node_slot",                // import: a typed node outside slot 0 keeps its stock id under an editor alias (off: refused, carried Raw)
    "codegen_nobody_listener",         // codegen: a bodiless node's listener ports are evaluated, so their sources are kept (off: left out)
    "accessor_order_float_store",      // op_lift: an inlined accessor's real or double result stored into its input member places it in the accessor order (off: only integer stores place)
    "accessor_order_inert_inlined",    // op_lift: of several unplaced inlined accessors, one whose body makes no engine call goes unlisted rather than leaving the node unordered (off: unordered)
    "codegen_nobody_head_trace",      // codegen: the trace a bodiless node's input accessor opens with is left out with that accessor (off: refused, no such accessor)
    "codegen_order_operator_after_pulls",   // codegen: refuses an operator input that shares an engine read with a sibling input and evaluates more of its own, in no recorded order (off: recompiles edges first, 4ddac101 differs)
    "codegen_actor_from_symbol_var",   // codegen: a symbol variable copied into an actor variable is its nodeid with -1 index words (off: WRITE_KIND_MISMATCH)
    "codegen_actor_table_nodeid",      // codegen: an actor literal loaded from the table is its 8-byte node id (off: 24 bytes copied)
    "codegen_soundsymbol_var_port",    // codegen: a sound symbol variable fills a type-code 3 port with its 4 bytes (off: the port keeps its literal)
    "rotation_module_default",         // graph: a rotation variable's initialize_graph default is emitted (off: ROTATION_NOT_AUTHORABLE)
    "codegen_rotation_load_skipped",   // codegen: load_graph reads past the rotation entries, as stock's does (off: they load)
    "codegen_assetelement_variable",   // codegen: an assetelement variable is a 32-byte member set and got by its hash (off: VAR_KIND_UNMEASURED)
    "data_vector_lane_pull",           // data edges: an inlined accessor's <member>_<lane> port pulls that lane of a vector output (off: nothing pulled)
    "data_vector_lane_read",           // data edges: a float port fed one lane of a vector variable names that lane (off: always x)
    "codegen_var_fed_operand_inlined", // codegen: a schema-less node whose only use is a variable read into it is an inlined operand (off: it needs a Bind)
    "codegen_expr_member_width",       // codegen: an engine input narrower than its value type is answered at its own width (off: the type's)
    "codegen_text_port_literal_wins",  // codegen: a type-code 5 text port with a literal ignores a wired variable, as stock's compiler does (off: a string variable wins)
    "codegen_symbol_variable_into_actor",   // codegen: a symbol variable fills an actor input's node id (off: VAR_PORT_TYPE)
    "symbol_into_actor",               // graph+codegen: a symbol output wires into an actor input and fills the actor's node id (off: refused)
    "raw_bind_null_symbol",            // lower: a Raw node's symbol port nothing sets, wires or reads gets ~0, as a typed node's does (off: 0)
    "flow_id_key_of_type",             // flow facts: an id key belongs to the variable of the type tested with it, not to one of another type under the same name (off: to both)
    "flow_keyed_retest_dead",          // flow facts: a keyed chain's dead re-test of a name already tested is skipped (off: ordered, and refused)
    "accessor_order_inlined_no_engine", // op lift: several inlined accessors in a body with no engine call of its own leave the called ones ordered (off: no order)
    "op_store_scale",                  // op lift: a multiply by a constant the node body applies to an inlined accessor's float before its store is in the DAG (off: dropped)
#include "lift_switches_w7_flow.inc"
#include "lift_switches_w7_funcout.inc"
#include "lift_switches_w7_pins.inc"
#include "lift_switches_w7_expr.inc"
#include "lift_switches_w7_import.inc"
#include "lift_switches_w7_spawn.inc"
#include "lift_switches_w7_tables.inc"
#include "lift_switches_w7_body.inc"
#include "lift_switches_w7_helper.inc"
#include "lift_switches_values.inc"
#include "lift_switches_rawparts.inc"
};

struct OffKind {
    std::string                name;
    std::atomic<unsigned long long> sites{0};
};

std::vector<std::unique_ptr<OffKind>>& off_kinds() {
    static std::vector<std::unique_ptr<OffKind>> kinds;
    return kinds;
}

bool is_switch(std::string_view name) {
    if (std::find(std::begin(kRuleSwitches), std::end(kRuleSwitches), name) != std::end(kRuleSwitches)) return true;
    const auto kinds = flow::recognizers();
    return std::any_of(kinds.begin(), kinds.end(), [&](const flow::Recognizer& r) { return r.recognize && r.kind == name; });
}

}  // namespace

std::vector<std::string> set_lift_kinds_off(const std::vector<std::string>& kinds) {
    std::vector<std::string> unknown;
    for (const std::string& k : kinds) {
        if (!is_switch(k)) unknown.push_back(k);
    }
    if (!unknown.empty()) return unknown;
    auto& off = off_kinds();
    off.clear();
    for (const std::string& k : kinds) {
        off.push_back(std::make_unique<OffKind>());
        off.back()->name = k;
    }
    return {};
}

bool lift_kind_off(std::string_view kind) {
    for (const auto& k : off_kinds()) {
        if (k->name == kind) {
            ++k->sites;
            return true;
        }
    }
    return false;
}

std::string lift_off_report() {
    std::string out;
    for (const auto& k : off_kinds()) out += k->name + " " + std::to_string(k->sites.load()) + "\n";
    return out;
}

std::vector<std::string_view> lift_switch_names() { return {std::begin(kRuleSwitches), std::end(kRuleSwitches)}; }

}  // namespace echo::script

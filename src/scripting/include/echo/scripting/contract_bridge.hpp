#pragma once

// `ScriptGraph` -> the contract's `script::GraphIR`, which is what `model::ScriptGraphBody` stores.
//
// ★ THIS USED TO BE A REFUSAL SITE, AND IT IS NOT ANY MORE. As frozen, `GraphIR` could not hold a
//   reconstructed graph: `NodeInst::instance_id` was a u32 against 64-bit ids that collide on 550 of
//   566 graphs -- and the DLL carries a separate `execute_node_<id>` body per full 64-bit id, so the
//   distinction is real even though WHAT it distinguishes is OPEN-L8 and undecided.
//   `Transition::to_node` was an i32 whose -1 sentinel shared a value space with 164 real targets,
//   and there was no data edge of any kind for 154,069 facts. So this function refused, per defect,
//   and the refusal WAS the escalation. Ruling R-SCR-1 widened the contract;
//   the conversion is now total and lossless, and the codes it used to raise
//   (SCR.IR.NODE_ID_COLLISION, SCR.IR.NODE_ID_NARROWED, SCR.IR.TARGET_SENTINEL_COLLISION,
//   SCR.IR.DATA_EDGES_UNREPRESENTABLE, SCR.IR.VARIABLE_NAME_UNHASHABLE) have no subject.
//
//   They are RETIRED, not deleted: `census_narrowing` still measures exactly what the narrowed
//   contract would have destroyed, and the harness publishes it. A number that stopped being a
//   refusal because the defect was fixed should still be visible, or the next reader has no way to
//   tell a solved problem from one nobody looked at.

#include <echo/scripting/graph.hpp>

namespace echo::script {

// Total and lossless. It still validates first: an ill-formed graph is refused here rather than
// stored in a Document, because `model::field_equal` cannot tell a malformed graph from a valid one.
Result<GraphIR> to_contract_ir(const ScriptGraph&);

// The way back, for codegen of a stored graph. Carries every member: the literal pool, and each
// function's start node, limit, accepted names, display name and parameter block on its FunctionDef.
ScriptGraph from_contract_ir(const GraphIR&);

// What the pre-R-SCR-1 contract would have had to destroy, counted rather than described. Retained
// as a MEASUREMENT after the refusals were retired.
struct NarrowingCensus {
    u32 nodes_total{};
    u32 nodes_with_nonzero_slot{};
    u32 nodes_colliding_under_u32{};   // distinct ids sharing a low dword with another id
    u32 targets_negative_as_i64{};
    u32 data_facts_unrepresentable{};  // wires + variable edges + variable writes + literals
};
NarrowingCensus census_narrowing(const ScriptGraph&);

}  // namespace echo::script

#pragma once
// X1a (SCRIPTING_V3 §4.3): a stock script's `next_node` replaced by a table lookup generated from its
// lifted (node, pin) -> target table. The lookup goes into a new executable section through the
// SectionWriter; every reference to the stock function (the binding slot's lea in setup_bindings, and
// any direct call) is redirected to it. The stock body stays in place, unreferenced.

#include <echo/scripting/lift_facts.hpp>
#include <echo/scripting/script_module.hpp>

#include <span>
#include <vector>

namespace echo::script {

struct NextNodePatch {
    std::vector<u8>  image;           // the patched DLL
    u32              stock_rva{};     // the stock next_node, left in place
    u32              generated_rva{}; // the table lookup in .echox
    u32              entries{};       // rows in the generated table
    std::vector<u32> binding_sites;   // file offsets of the disp32 of each lea in setup_bindings
    std::vector<u32> call_sites;      // file offsets of the rel32 of each direct call/jmp elsewhere
};

// Refuses SCR.NEXTNODE.NO_SYMBOL, SCR.NEXTNODE.NO_REFERENCE (nothing takes or calls next_node's
// address), SCR.NEXTNODE.CONFLICT (one key with two targets), or the SectionWriter's refusals.
Result<NextNodePatch> patch_next_node(const ScriptModule& stock, std::span<const LiftedExitEntry> table);

// The patched image differs from the stock one inside the original sections only at the redirected
// disp32 fields, and each of those now resolves to the generated function. Refuses SCR.NEXTNODE.DIFF.
Status verify_next_node_patch(std::span<const u8> stock, const NextNodePatch& patch);

}  // namespace echo::script

#pragma once

// STAGE 2 (06 s6.2.6): the CODE LIFT. `next_node`'s compiled comparison tree becomes an explicit
// (node, pin) -> target table.
//
// ★ THERE IS NO CONTAINER TO PARSE. The execution edge list is not data in a file: it is a tree of
//   compare-and-branch instructions, and the only route to it is program analysis over the shipped
//   machine code. That is why this is a symbolic executor and not a codec.
//
// WHY THIS IS TRACTABLE, and why it can be exact rather than best-effort. Corpus-wide `next_node`
// uses ELEVEN mnemonics and nothing else -- cmp je movabs jne mov ret test jg jmp or, plus
// `repz ret` -- with ZERO calls, ZERO indirect jumps and ZERO memory operands in 567 / 567 files.
//
// ★ THE ACCEPTED SET IS TWELVE, AND THE TWELFTH IS NOT IN THE CORPUS. `jle` is accepted as the
//   EXACT INVERSE of `jg` -- one `gt` sense flag, not a second copy of the interval algebra. No
//   shipped script contains one: MSVC picks whichever sense makes the fall-through cheaper, and for
//   the comparison trees THIS TREE'S EMITTER generates it picks `jle` at the outermost pivot.
//   Refusing a correct comparison tree is a guard failing true input, which is the worse failure.
//   The corpus regression is the control: 567 / 567 still lift and every table entry is unchanged.
// It is a pure function of two integer registers (rcx = node id, rdx = exit pin). So its behaviour
// depends on its inputs ONLY through comparisons against constants in its own body, the input space
// partitions into finitely many equivalence classes, and enumerating one path per class is a
// COMPLETE case analysis rather than a sample.
//
// ★ ANYTHING OUTSIDE THE WHITELIST REFUSES. The lifter is built to fail loudly rather than guess,
//   which is what makes a corpus-wide yield figure honest by construction (s8).
//
// ★ THREE PROPERTIES OF THE LOWERING THIS DEPENDS ON, all measured rather than assumed. The third
//   was relied upon and NOT listed here, which is how a hang reached a user-facing input path:
//
//   * THE CFG IS ACYCLIC -- 567/567, proved by iterative Tarjan SCC over the real CFG, despite
//     16,882 backward branches (they are shared tails, not loops). Path enumeration over a cyclic
//     graph does not terminate, and the PATH budget cannot see it because a cycle re-walks ONE path
//     and the counter only advances at a `ret`. `lift_dispatch_body` therefore carries an exact
//     per-path step bound and refuses `SCR.LIFT.CYCLIC_DISPATCH`. THE CORPUS BEING ACYCLIC IS NOT A
//     REASON TO OMIT THE CHECK: the input is a user-supplied map package, not the stock corpus.
//
// The other two:
//   * FLAGS ARE SHARED ACROSS A FORK. MSVC emits one `cmp` feeding TWO conditional jumps (`jg` then
//     `je` on the same flags) to lower a three-way pivot -- 10,405 `jg` sites corpus-wide. Flag
//     state is therefore live state that must travel along each forked path; a walker that
//     re-derives the predicate at each jump either finds no comparison in scope or invents the wrong
//     one, and silently mis-wires or drops edges.
//   * NODE IDS ORDER SIGNED. An id is (int32 slot) << 32 | (uint32 hash) and the compiler's `jg` is
//     SIGNED greater. The exit pin beside it in the same table is a hash and orders unsigned.

#include <echo/scripting/lift_facts.hpp>
#include <echo/scripting/script_module.hpp>

#include <span>
#include <vector>

namespace echo::script {

struct LiftStats {
    u32 instructions{};        // decoded, after the int3 alignment tail is stripped
    u32 instructions_visited{};// reached by >= 1 enumerated path -- V1's coverage measure
    u32 paths{};               // enumerated equivalence classes
    u32 table_entries{};       // (node, pin) -> target rows
    u32 default_exits{};       // paths whose node is pinned and whose pin is free
    u32 open_paths{};          // paths whose NODE is free and whose target is not "no successor"
    u32 no_successor_leaves{};  // returns of -1
    // Table rows whose key was pinned by a 32-BIT comparison, which reads only the low half of the
    // operand. The shipped function really does branch that way, so this is not an approximation of
    // the code -- but "the key is v" and "the key's low half is v" are different claims and the
    // difference is published rather than folded into the row.
    u32 entries_from_32bit_compare{};
};

// Lifts one module's `next_node`. The table it fills is `LiftFacts::exit_table`; `default_exits` is
// filled too, and stage 3 refuses those (no shipped script has one).
Result<LiftStats> lift_next_node(const ScriptModule&, LiftFacts&);

// Decodes and lifts an arbitrary body. Exposed so a harness can drive the lifter over bytes it
// chose, including deliberately-corrupted ones.
Result<LiftStats> lift_dispatch_body(std::span<const u8> body, std::string_view subject,
                                     LiftFacts&);

}  // namespace echo::script

#pragma once

// The shipping backend's front half (06 s6.2.8): ScriptGraph -> C++ source, which MSVC then compiles
// into the module. Splitting the generator out from `CodegenBackend::emit` is deliberate: this half
// is a PURE FUNCTION of the graph and its schema, so it can be driven, diffed and round-tripped
// without a toolchain, and the round-trip harness does exactly that.
//
// TWO THINGS THIS FILE GETS RIGHT BECAUSE THE ENGINE WAS READ FIRST, and both would have been
// natural to get wrong:
//
//   * ★ PORT OFFSETS ARE NEVER BAKED. `<CLASS>::<port>_offset` is an `int` SLOT the engine fills at
//     load, every run, from its own `S<Type>NodeData` field layout. We are told the offsets; we do
//     not choose them and we must not know them. A generator that emitted a recovered offset as a
//     constant would be writing down a number that is handed over fresh each load.
//   * ★ THE PORT STRING IS THE WIRE STRING, from the DLL `Bind` scan -- never the PDB member
//     spelling. The engine is given "position.x" and "debugname"; the PDB spells the same two
//     members `position_x_offset` and `output_debugname_offset`. An emitter fed member spellings
//     compiles cleanly, binds NOTHING, and fails only in-engine.
//
// `next_node` is generated as an explicit comparison tree rather than a table lookup, because that
// is what the stage-2 lifter can read back: its measured whitelist has no memory operands, and the
// pin half must dispatch by EQUALITY only -- an ordered compare on an unsigned pin would emit `ja`,
// which is outside the whitelist and is not what the engine does either.

#include <echo/scripting/graph.hpp>

#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace echo::script {

// One port of one type, as the engine is told it.
struct PortSpec {
    std::string name;        // ★ the WIRE string. See the header note.
    int         type_code{};  // 0 int, 1 float, 2 CSymbol64, 3 CSoundSymbol,
                              // 4 bool, 5 char const*, 6 CFixedStringT<64>, 7 SScriptActorData.
};

// A type's whole authoring schema. `typehash` must be the registered one: the engine resolves the
// node function by hash, and an unregistered hash is fatal in-engine.
struct TypeSchema {
    u64                   typehash{};
    bool                  is_expression{};
    bool                  unbound{};   // the shipped PDBs declare it, no DLL binds it: no Bind, its statics stay zero
    std::vector<PortSpec> ports;

    // ★ EXPRESSIONS ONLY, and the one thing `ports` cannot carry. A node PUSHES its ports into the
    //   engine's buffer; an expression is handed a callback the engine PULLS from, and it is asked
    //   for its inputs by 64-bit NAME HASH, never by string -- measured: 0 of 2,448 shipped `Get`
    //   bodies reference any printable string, while `Bind` bodies contain thousands. These are
    //   those hashes, in the order the shipped `Get` tests them. `ports` holds the OUTPUT side.
    //
    //   The engine passes the value type alongside the hash, so it is not carried here: the callee
    //   is TOLD the type at call time, which is what a size-taking copy needs. Measured over the
    //   1,045 keys of all 329 readable classes, no hash is ever asked for under two different value
    //   types within one class, so the hash alone is a sufficient key.
    //
    //   ★ ABSENT AND EMPTY ARE DIFFERENT ANSWERS, which is why this is an optional and not just a
    //     vector. `std::nullopt` means the shipped dispatch was NOT read and the key set is
    //     unknown -- a refusal. An empty vector means it WAS read and the type takes no inputs at
    //     all, which is 74 of the 403 expression classes: their whole `Get` is `ret`. Collapsing
    //     the two would emit an input-less `Get` for a type whose inputs we simply could not see.
    std::optional<std::vector<u64>> get_inputs;

    // EXPRESSIONS ONLY: the node-struct member behind each `get_inputs` hash, the value type it is
    // answered under and its width (catalog EXPRESSION_INPUTS.tsv). A hash with no row here is an
    // input codegen cannot fill, so it refuses the expression rather than answer zeros.
    struct Input { u64 hash{}; std::string member; int valtype{-1}; u32 size{}; };
    std::vector<Input> input_members;
};

// type_class (the DLL's class spelling, as the PDB frame map carries it) -> schema.
using SchemaTable = std::unordered_map<std::string, TypeSchema>;

// The lowest type code the engine's `LookupDataBinding` switch accepts, and the highest. A code
// outside this range hits `default: return` and binds nothing at all, silently -- so it is refused
// here rather than emitted.
inline constexpr int kMinTypeCode = 0;
inline constexpr int kMaxTypeCode = 7;

struct FeatureUse { u32 node; u32 key; };   // node: the AuthoredGraph id; 0 = the script as a whole

struct GeneratedModule {
    std::string              cpp;
    std::vector<std::string> types;         // every type emitted, in emission order
    std::size_t              exit_rows{};   // rows the generated next_node encodes
    // S3 I-S1, filled by generate() (graph_commands.hpp): the proof keys this module's code is made of, grammar
    // S3 4.3, interned, and which node each belongs to (a multiset: a node holds a key once per use).
    std::vector<std::string>              feature_keys;
    std::vector<FeatureUse>               features;
    std::vector<std::pair<u32, u64>>      fragment_hashes;   // node -> hash of normalize_fragment(its fragment)
    // filled by generate_cpp: the `save:` keys of the sections save_graph and load_graph carry entries in
    std::vector<std::string>              save_keys;
    // filled by generate: each lowered expression root's consumer port and `op:` body (the proof's `tree:` keys)
    struct RootBody { u32 node{}; std::string port; std::string body; };
    std::vector<RootBody>                 root_bodies;
    // filled by generate: lower()'s folded On Events and the nodes carrying their listeners (the `fold` keys)
    struct EntryFold { u32 on_event{}; u32 target{}; };
    std::vector<EntryFold>                entry_folds;
    // filled by generate_cpp under lowered ids, which generate renumbers to the editor's: each node parameter whose
    // value chose the code emitted, `<parameter>=<value>`, as the planner read it (the proof's `shape:` keys)
    struct NodeShape { u64 node{}; std::string choice; };
    std::vector<NodeShape>                shapes;
};

// Replaces only the token positions that carry values, never shape (S3 4.3, closed list; proof_ledger.cpp):
// the hex id in symbol names and next_node targets, numeric literals, text literals, `d-><member>` names,
// 16-digit hash constants. A new position is a code change with a test (proof_tests).
std::string normalize_fragment(std::string_view cpp_fragment);

// Graph -> C++. Refuses, by name and with the reason, rather than emitting a guess:
//   SCR.CODEGEN.NO_NODES            the graph has nothing to emit
//   SCR.CODEGEN.NO_SCHEMA           a node's type is not in the schema table
//   SCR.CODEGEN.BAD_TYPE_CODE       a port's type code is outside the engine's switch
//   SCR.CODEGEN.PORT_NAME_COLLISION two wire strings fold to one C++ member spelling
//   SCR.CODEGEN.UNSUPPORTED_CHANNEL the graph uses a channel this generator cannot emit yet
//   SCR.CODEGEN.NODE_AS_EXPRESSION  a requested expression declaration names an execution node
//   SCR.CODEGEN.GET_KEYS_UNREAD     an expression's shipped `Get` dispatch could not be read
//   SCR.CODEGEN.GET_KEY_COLLISION   one input hash appears twice, so a slot would be unreachable
//
// `expression_types` names expression types to DECLARE in the module -- their `Bind` and their
// `Get`. It is a separate argument, and not derived from the graph, because it cannot yet be:
// `ScriptGraph::expression_roots` carries an unparsed source `body` per driven port, and turning
// that text into typed expression instances is a front end this tree has not built. Declaring the
// types is the half that the shipped DLLs settle; wiring them to ports is the half that is open.
Result<GeneratedModule> generate_cpp(const ScriptGraph&, const SchemaTable&,
                                     std::span<const std::string> expression_types = {});

// Census only: every refusal generate_cpp's stages give when each runs on past the others' refusals, where
// generate_cpp itself stops at the first refusing stage. `unreached` names each stage whose input was a refused
// stage's plan, so its refusals (if any) are not in the list.
struct CodegenCensus {
    std::vector<Diagnostic> refusals;
    std::vector<std::string> unreached;
};
CodegenCensus codegen_refusals(const ScriptGraph&, const SchemaTable&, std::span<const std::string> expression_types = {});

namespace detail {
inline bool g_mutant_census_first_refusal_only = false;   // test seam: the census as generate_cpp answers
}

// `position.x` -> `position_x`: the member spelling MSVC will put in the PDB. Exposed because the
// round-trip check has to predict the symbol name it will read back.
std::string port_member(std::string_view wire_name);

// validate(), except that a type-code 5 text port may carry a literal beside the variable it ignores.
Status validate(const ScriptGraph&, const SchemaTable&);

namespace detail {
inline bool g_mutant_bind_unbound = false;   // must-fail lever: an unbound class gets a Bind and a setup_bindings call
}

}  // namespace echo::script

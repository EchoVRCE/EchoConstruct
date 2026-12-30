#pragma once
// The script stage: each authored graph -> generated C++ -> S1's pinned MSVC -> a validated DLL named
// by its map-scoped scriptasset (A4). The DLLs travel inside the .kfclvl (overlay/scripts/), and
// every CScriptCR row the document carries must name one of them or a stock script: a row that
// points at a graph of THIS map that did not compile is refused, never shipped dangling.
#include <echo/scripting/build.hpp>
#include <echo/scripting/event_registry.hpp>
#include <echo/scripting/dll_cache.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/target_sets.hpp>

#include <filesystem>
#include <functional>
#include <future>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace echo {

// A node of an authored graph whose code no proof covers (S3 I-S9). It exports, and every Play and Export surface
// lists it, every start. node 0 is the script as a whole; why: no_ledger | no_proof | stale | raw | save_budget.
struct UncheckedPart {
    std::string              graph;
    u32                      node{};
    std::string              type;
    std::vector<std::string> keys;
    std::string              why;
    friend bool operator==(const UncheckedPart&, const UncheckedPart&) = default;
};

// Where a carried or rekeyed script came from (row 67). Readers read `origin` before `graph`.
struct ScriptOrigin {
    enum class Scope : u8 { None, Carried, Rekeyed } scope = Scope::None;
    u64 source_asset = 0;
};

struct CompiledScript {
    std::string                graph;
    u64                        asset{};
    std::vector<u8>            dll;
    std::vector<UncheckedPart> unchecked;
    u64                        save_bound{};   // S3 P11: no save of the module is larger (save_budget.hpp)
    ScriptOrigin               origin{};
    std::vector<u8>            program;        // what a PC map holds instead of a DLL (docs/formats/client_script.md)

    // Either form holds an id as 8 plain bytes, except the few a compiler splits.
    std::span<const u8> bytes() const { return dll.empty() ? std::span<const u8>(program) : std::span<const u8>(dll); }
};

// One proof gap of a module, as S3 P1's proof_report gives it.
struct ScriptProofGap {
    u32         node{};
    std::string key;
    std::string why;
};
// The proof view the stage reads: S3 P1's ProofLedger through proof_report. Empty is ProofLedger::none(): every node
// of every authored graph is an unchecked part.
using ScriptProof = std::function<std::vector<ScriptProofGap>(const script::AuthoredGraph&, const script::GeneratedModule&)>;

// Every compiled module carries the hash of the C++ it was built from, as the .rdata string
// "EMK2-GRAPH-SOURCE:<16 hex>". The export regenerates the C++ from the graph it is shipping and
// compares, so a DLL built from an older edit of the graph (or from no graph at all) cannot ship.
u64                script_source_hash(std::string_view generated_cpp);
std::string        script_build_source(std::string_view generated_cpp);   // the C++ plus the marker
std::optional<u64> embedded_source_hash(std::span<const u8> dll);

// I8's export host check: run on a compiled module, given every node type its graph emitted. Blocking
// diagnostics refuse the export. It runs once per cache key; a pass is recorded in the entry.
using ScriptHostCheck =
    std::function<Status(const std::filesystem::path& dll, std::span<const std::string> node_types)>;

namespace detail {
// StubDebugNames: the module's script_debug_names answers only type 1, as L5's stub did. The source
// marker still matches the graph, so only the I8 host check can refuse it (the editor selftest's must-fail).
// DropsUnchecked: modules ship without their unchecked parts (S3 P10's stage_drops_unchecked).
enum class ScriptStageMutant { None, StubDebugNames, DropsUnchecked };
}  // namespace detail

struct ScriptStageInput {
    const model::Document*      document{};
    const script::GraphStore*   graphs{};
    const script::NodeCatalog*  catalog{};
    std::string                 map_name;
    std::filesystem::path       work_dir;   // unused since I5: modules build in the cache's own store
    script::ToolsetQuery        toolset;
    script::ScriptDllCache*     cache{};    // null: ScriptDllCache::shared()
    ScriptHostCheck             host_check; // empty: script::script_host_check, the shipped checker
    detail::ScriptStageMutant   mutant{};
    const script::EventRegistry* events{};   // the project's minted events; null: stock event names only
    ScriptProof                 proof;      // empty: ProofLedger::none()
    // The level's runtime lights and authored material values for target-set graphs (GOALFLASH-V3 §4.3). Null, or not
    // Ship mode: compile_scripts, verify_compiled_scripts and the Quest step refuse such a graph SCR.SET.NO_SOURCE.
    std::shared_ptr<const script::TargetSource> targets;
    bool (*game_script)(u64 asset){};   // whether the game ships this script; null: nothing is known to be the game's
};

// Compiles every graph the document's CScriptCR rows reference under `map_name`. A graph nothing
// references is not compiled (it would ship as dead weight). Refusals, all Blocking:
//   SCR.TOOLCHAIN.MISSING        with the plain-language install step
//   SCR.GRAPH.*                  a node or construct codegen does not support, by name
//   SCR.STAGE.MAP_RENAMED        a row names this map's graph under another map name
//   SCR.STAGE.BUILD              the compiler or linker failed (its output quoted)
//   SCR.STAGE.PE                 the module failed pe_validate
//   SCR.CACHE.*                  the script cache could not store or lock the module
//   (host_check's own codes)     the I8 host check refused the module
// Graphs build in parallel on the cache's workers; a graph whose key is already cached is not
// compiled. Codegen runs on the calling thread, which must own the document for the call.
Result<std::vector<CompiledScript>> compile_scripts(const ScriptStageInput&);

// The same graphs as programs, which is what a PC map ships: no compiler, and nothing is started. Refuses as
// compile_scripts does before it compiles, and for a statement a program has no instruction for.
Result<std::vector<CompiledScript>> build_script_programs(const ScriptStageInput&);
// One of them, attached to an object or not.
Result<CompiledScript> build_script_program(const ScriptStageInput&, const std::string& graph);

// The program of one script: `module` is what `graph` generated.
Result<std::vector<u8>> script_program(const script::GeneratedModule& module, const script::AuthoredGraph& graph, const script::NodeCatalog&);

// The unchecked parts of every graph compile_scripts would build for `in`, without compiling: the list the stage
// stamps into its CompiledScripts, in graph then node order. A graph that does not generate adds nothing (the stage
// refuses it). Codegen runs on the calling thread, which must own the document.
std::vector<UncheckedPart> unchecked_parts(const ScriptStageInput&);
// One generated graph's unchecked parts under `in.proof`, whether or not anything runs it (the MCP compile verdict).
std::vector<UncheckedPart> graph_unchecked_parts(const ScriptStageInput& in, const std::string& graph_name,
                                                 const script::AuthoredGraph&, const script::GeneratedModule&);

// The export report's script lines: `scripts: <graph> tier=<proven-parts|unchecked> parts=<n> save_bound=<bytes>` per
// module (n: its unchecked parts), then `  unchecked: node <id> (<type>) why=<why> keys=<k>,...` per part.
std::vector<std::string> script_report_lines(std::span<const CompiledScript>);

// The editor's background build of one graph after an edit. Codegen runs here, on the thread that
// owns the document; the cache's worker receives only the TU text, so later edits cannot reach the
// build. `toolset` is resolved once by the caller, not per edit. An export of the same graph while
// this runs shares its compile.
Result<std::shared_future<script::ScriptDllCache::Built>> prebuild_script(const ScriptStageInput&,
                                                                          const script::MsvcToolset& toolset,
                                                                          std::string_view graph);

// A graph attached to the level's owner (script::level_root) loads in game and never ticks (L8a
// rung B). Blocking SCR.EXPORT.HOST_LEVEL_OWNER per such graph, naming it and the owner's nodeid.
Status verify_script_hosts(const model::Document&, const script::GraphStore*, std::string_view map_name);

// A per-actor override row (a CScriptCR `intdata`, `realdata`, ... row) whose name is one variable of the
// graph and whose non-zero id is another variable's id key, of the row's kind. script_set_variable
// answers such a row by the order of its compare chain, which the graph does not carry, so it is never
// exported (no stock level holds one: mod_load --cross-keys). The message names both variables; none
// when the row is not crossed.
std::optional<std::string> crossed_override_row(const script::AuthoredGraph&, script::VarKind row_kind, u64 row_id, u64 row_name);

// Blocking SCR.EXPORT.VAR_ID_CROSSED for each crossed override row on a CScriptCR row that attaches one
// of this map's graphs, naming the graph, the actor and both variables.
Status verify_script_rows(const model::Document&, const script::GraphStore*, std::string_view map_name);

// A script row that carries the name of a graph of this map (of `graphs`, more than one when they share it) and asks for
// a script neither the map nor the game has: it was attached while the map had another name.
struct ScriptOfAnotherName {
    script::Attached         row;
    std::vector<std::string> graphs;
};
std::vector<ScriptOfAnotherName> scripts_of_another_name(const model::Document&, const script::GraphStore&, std::string_view map_name,
                                                         bool (*game_script)(u64 asset));

// Blocking SCR.STAGE.MAP_RENAMED for each of them: the built map would not have the script the object asks for.
Status verify_script_map_name(const model::Document&, const script::GraphStore*, std::string_view map_name, bool (*game_script)(u64 asset));

// Every graph a CScriptCR row of this map attaches must ship as a module built from its current
// state. Refusals, all Blocking:
//   SCR.EXPORT.SCRIPT_MISSING   no module was built for an attached graph
//   SCR.EXPORT.SCRIPT_STALE     the module's embedded source hash is not the graph's current C++
//   SCR.GRAPH.*                 the graph no longer generates (forwarded from codegen)
Status verify_compiled_scripts(const ScriptStageInput&, std::span<const CompiledScript>);

}  // namespace echo

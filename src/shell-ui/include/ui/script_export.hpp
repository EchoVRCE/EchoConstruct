#pragma once
// The script side of an export, shared by the Graph panel and every headless build (echo_play,
// l1_maps): where the node catalogue lives, and the provider that compiles a level's attached
// graphs. An export with an attached graph always compiles it; no build path ships the row alone.
#include <ui/map_builder.hpp>

#include <echo/scripting/build.hpp>
#include <echo/scripting/dll_cache.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/node_docs.hpp>
#include <filesystem>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace echo::script {
class ProofLedger;
}

namespace echo::ui {

struct ScriptCatalogFiles {
    std::filesystem::path catalog_dir;
    std::filesystem::path exit_pins;
    std::filesystem::path census;   // the committed recompile census (lift_census.tsv); empty when not found
};

// Beside the executable (the build copies it to <exe>/script/), else a source checkout above the
// working directory.
std::optional<ScriptCatalogFiles> find_script_catalog_files();

// Loaded once per process; nullptr with `error` set when it is missing or unreadable.
const script::NodeCatalog* script_catalog(std::string* error = nullptr);

// What loading a catalogue gave: the catalogue (or why not) and the load's non-blocking findings, such as
// SCR.GRAPH.HELPER_LEDGER_SEAL. script_catalog() keeps the first load's; preflight shows its warnings.
struct ScriptCatalogLoad {
    std::optional<script::NodeCatalog> catalog;
    std::string                        why;
    std::vector<Diagnostic>            warnings;
};
ScriptCatalogLoad load_script_catalog(const ScriptCatalogFiles&);
std::span<const Diagnostic> script_catalog_warnings();

// P3's node docs over script_catalog(), from the stock script data folder; loaded once per process, shared by
// the palette and the MCP reads. nullptr without the catalogue.
std::shared_ptr<const script::NodeDocs> script_node_docs();

// The proof ledger the census generated from the user's own game data (script::proven_features_file under the
// editor's data folder), checked against this build's codegen, oracle and catalogue and the open game files. It is
// reloaded when the file or the game files change, and a ledger once returned stays valid for the process. Without
// the file or game files, or with stale proof data, it proves nothing and every authored graph reports unchecked;
// `status` says which.
const script::ProofLedger& script_proof_ledger(std::string* status = nullptr);
// Whether that ledger says anything: false without a current census, when "unchecked" would mark every part.
bool script_proof_known();
// The extracted game files the ledger's corpus stamp is checked against.
void set_proof_corpus(const std::filesystem::path& corpus);

// A copy of the store's current graphs (each graph is shared and immutable, so this is cheap).
std::shared_ptr<script::GraphStore> snapshot_graphs(const script::GraphStore&);

// %TEMP%\echo_editor_scripts_<pid>: one per process, so two editors never share object files.
std::filesystem::path script_work_dir();

// The editor selftest's must-fail only: every later export builds its modules with this mutant.
void set_script_export_mutant(echo::detail::ScriptStageMutant);
echo::detail::ScriptStageMutant script_export_mutant();

std::shared_ptr<const script::EventRegistry> snapshot_events(const script::EventRegistry&);

// What a script provider compiles from. `events` is the project's kept event names (EditorSession::project_events):
// a graph listening to a project event compiles only when code generation can spell it. `corpus` gives target-set
// graphs their Ship source; empty, such a graph is refused SCR.SET.NO_SOURCE. All three are required, so a caller
// cannot leave the corpus out by accident.
struct ScriptProviderSource {
    ScriptProviderSource(std::shared_ptr<const script::GraphStore> graphs, std::shared_ptr<const script::EventRegistry> events,
                         std::filesystem::path corpus)
        : graphs(std::move(graphs)), events(std::move(events)), corpus(std::move(corpus)) {}
    std::shared_ptr<const script::GraphStore>    graphs;
    std::shared_ptr<const script::EventRegistry> events;
    std::filesystem::path                        corpus;
};
// The Graph panel's Play source: `graphs` with the session's project events and corpus, as Export reads them.
ScriptProviderSource session_script_source(const EditorSession&, std::shared_ptr<const script::GraphStore> graphs);

// Compiles the source's graphs against the document and map name it is called with, in a per-process work dir.
ScriptProvider script_provider(ScriptProviderSource);
// The stage input script_provider compiles from (the `paths agree` test compares it with export_script_stage_input).
ScriptStageInput provider_stage_input(const model::Document& doc, const ScriptProviderSource& source, const script::NodeCatalog* catalog,
                                      std::string_view map, const std::filesystem::path& work_dir);

// The Graph panel's background build of one graph as Export makes it, on a worker over the caller's snapshots.
std::future<Result<CompiledScript>> start_prebuild(std::shared_ptr<const model::Document> doc, ScriptProviderSource source,
                                                   const script::NodeCatalog* catalog, std::string map, std::string graph);

}  // namespace echo::ui

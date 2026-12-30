#pragma once
// Save as my pattern..., Export graph... and Import graph... (SC-09), shared by the graph panel and the agent's
// graph.* ops, and the paste that marks its target graph (N2). No ImGui: agent_batch_tests link this.
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <echo/distribution/stock_index.hpp>
#include <echo/persistence/project.hpp>
#include <echo/scripting/graph_starters.hpp>
#include <echo/scripting/user_patterns.hpp>
#include <ui/controller.hpp>

namespace echo::agent {

// The map's objects as a graph file or the clipboard names them. Both hold on to the document.
script::ObjectNameOf names_in(const model::Document&);
script::ObjectByName lookup_in(const model::Document&);

// Empty: Export graph may run. Else the sentence shown beside the disabled item: stock content, or the graph's
// derived_from mark (D11 is open, so a stock-derived graph's structure stays home too).
std::string export_refusal(const ui::EditorController&, std::string_view graph_name, const script::AuthoredGraph&);

// One Export graph with everything it takes from the open map, so that a worker can finish it.
struct GraphExport {
    script::AuthoredGraph      graph;
    std::map<u64, std::string> object_names;
    bool                       marked{};      // carries a derived_from mark
    std::filesystem::path      corpus, hash_cache, file;
};
GraphExport graph_export(const ui::EditorController&, std::string_view graph_name, const script::AuthoredGraph&, std::filesystem::path file);
// Writes the file through write_graph_file, its bytes checked against the 4 KiB blocks of every file of the game (no game
// folder refuses). On a worker, unless game_files_ready said yes: see kept_game_guard. Stopped: nothing is written.
Status run_graph_export(const GraphExport&, std::shared_ptr<dist::HashProgress> = nullptr);
// Whether run_graph_export may now run on this thread. E_BUSY, with how far it is, while a worker reads the game's
// files: the first call starts it, and the caller asks again later. Main thread only.
Status game_files_ready(const std::filesystem::path& corpus);

struct ImportedGraph {
    script::Edit             edit;
    std::vector<u32>         nodes;
    std::vector<std::string> unresolved;   // object names the open map has no single match for; those inputs are unset
};
// The file's objects found by name in the open map, inserted with fresh ids at (x, y). Every node is kept.
Result<ImportedGraph> import_graph(const ui::EditorController&, const script::NodeCatalog&, const script::AuthoredGraph& into,
                                   const std::filesystem::path& file, float x, float y);

// `selection` is the graph itself when nothing is selected. Empty: Save as my pattern may run.
std::string save_pattern_refusal(const ui::EditorController&, std::string_view graph_name, const script::AuthoredGraph& selection);
Status      save_pattern(const ui::EditorController&, std::string_view graph_name, const script::AuthoredGraph& selection,
                         const std::filesystem::path& folder, std::string_view title);

// One undo entry: the graph edit and, when a paste brings a stock mark into the graph, that mark (journaled with it).
persist::AuthoredCommand graph_edit_step(const ui::EditorController&, const std::shared_ptr<script::GraphStore>&, const std::string& graph_name,
                                         std::shared_ptr<const script::AuthoredGraph> after, std::string label,
                                         const std::optional<model::DerivedMark>& mark, CommandId coalesce = CommandId{0});

}  // namespace echo::agent

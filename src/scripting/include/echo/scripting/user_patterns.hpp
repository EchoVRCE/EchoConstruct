#pragma once
// My patterns and graph files (WAVE6 4.2 S0; W6-PATTERNS implements the files). The stock gate (N1, N2) is real
// from S0 on: Export graph, Copy, Paste and Save as my pattern all ask graph_share_refusal.
#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/scripting/graph_commands.hpp>

namespace echo::script {

using ObjectNameOf = std::function<std::string(u64 actor_id)>;             // the referenced object; "" when unnamed
using ObjectByName = std::function<std::optional<u64>(std::string_view)>;  // nullopt unless exactly one match

// True when `bytes` hold one of the game's own 4 KiB blocks. Scripting cannot see distribution, so the shell binds
// it to the editor's stock facts: ui::make_editor_stock_facts(stock, StockFactsUse::Publish) gives cdn-integ's
// nevrmap::IndexStockFacts, and the check is `facts->find_stock_block(bytes).has_value()`. Facts that cannot be
// built (no corpus, unreadable game files) leave it unset, which refuses.
using StockBlockIn = std::function<bool(std::span<const u8>)>;

struct StockCheck {
    StockBlockIn block_in;
    // The graph, or the clipboard payload, carries a stock graph's derived_from mark (N2). Refused until D11.
    bool derived_mark{};
};

struct GraphFile { AuthoredGraph graph; std::vector<std::string> unresolved; std::vector<Diagnostic> notes; };

// N1: what only an imported stock graph carries (raw_edges, raw_functions, raw_variables, literal_pool,
// save_counters, node_traces, an entry_order). Content, not provenance: AuthoredGraph has no origin field.
bool graph_stock_content(const AuthoredGraph&);

// The one gate for content leaving the map. Empty: it may go. Else the reason to show beside the disabled item.
// `leaving` is the bytes that would leave: the written file for Export graph, serialize() of the selection for Copy
// and Save as my pattern. Refuses on graph_stock_content, on the derived mark, and on a stock block in `leaving`
// (unset block_in refuses non-empty bytes). A non-empty literal_pool already refuses, so its values need no separate
// scan. One-shot, never per frame: it is O(graph + bytes).
std::string graph_share_refusal(const AuthoredGraph&, std::span<const u8> leaving, const StockCheck&);

// "ecgraph 1\n" + names table + serialize(). Refused (SCR.GRAPHFILE.STOCK) when graph_share_refusal, over the
// bytes it would return, is not empty.
Result<std::string> write_graph_file(const AuthoredGraph&, const ObjectNameOf&, const StockCheck&);
// The file's ids; never drops a node. Insertion goes through insert_pattern, which mints fresh ids.
Result<GraphFile>   read_graph_file(std::string_view, const ObjectByName&);
// Patterns stay in the user's folder; a selection with stock content is refused (SCR.PATTERN.STOCK). The caller
// checks the derived mark with graph_share_refusal first.
Status              save_user_pattern(const std::filesystem::path& folder, std::string_view title,
                                      const AuthoredGraph& selection, const ObjectNameOf&);

}  // namespace echo::script

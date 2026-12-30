#pragma once
// S1c: a stock script opened in the Graph panel as its Tier C view, and the structural edits (X1b) the
// author makes on it. The view draws the lifted exit table after the author's edits; each gesture is one
// persist::author_set_stock_graph_edits command on the editor's undo stack.
#include <echo/document-model/command_stack.hpp>
#include <echo/document-model/commands.hpp>
#include <echo/scripting/stock_edits.hpp>
#include <echo/scripting/view_graph.hpp>

#include <filesystem>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace echo::script {

struct StockStructure {
    u64                                 asset{};
    std::shared_ptr<const ViewGraph>    view;
    std::vector<LiftedExitEntry>        stock;          // sorted by (from, pin_key)
    std::shared_ptr<const ScriptModule> module;         // null when the structure is read-only
    std::string                         not_editable;   // empty when X1a can patch the script; else why not
};

// The view, the lifted exits and whether X1a can rebuild this script's next_node (the X1a-eligible set).
Result<StockStructure> open_stock_structure(const std::filesystem::path& corpus, u64 asset,
                                            const NodeClassTable& fallback);

struct StockViewNode {
    u64              id{};
    std::string      label;      // the class, or "Unknown node <id>"
    bool             unknown{};
    NodePosition     at;
    std::vector<u64> exits;      // the node's stock exit pins, sorted; an edit never removes a pin
};

struct StockViewLink {
    u64 from{};
    u64 pin_key{};
    u64 to{};
};

struct StockView {
    std::vector<StockViewNode> nodes;
    std::vector<StockViewLink> links;   // exits that lead somewhere after the edits
};

// What the panel draws: every view node, every endpoint of a stock exit, and the edited table's links.
StockView stock_view(const StockStructure&, std::span<const StockEdit> edits);

// The author's edit list with `edit` appended, when the whole list still applies to the stock table.
// Refuses SCR.EDIT.READ_ONLY on a script outside the X1a set, else X1b's own refusal.
Result<std::vector<StockEdit>> add_stock_edit(const StockStructure&, std::span<const StockEdit> made, StockEdit edit);

// "exit 2", or the port hash when the pin is a 64-bit name hash.
std::string stock_exit_label(u64 pin_key);

}  // namespace echo::script

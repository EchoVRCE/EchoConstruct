#pragma once
// X1c: the project's structural edits of stock script graphs (Document::stock_graph_edits). One gesture
// is one journal entry holding the asset's whole edit list before and after, so undo, redo, the journal
// and the snapshot all carry the same ordered list.
#include <echo/persistence/project.hpp>

#include <string>
#include <vector>

namespace echo::persist {

// The asset's edit list becomes `next`; an empty `next` removes the asset's row. Undo restores the list
// `doc` holds now. Refuses PRJ.STOCK_EDIT.KIND on an op whose kind is not a script::StockEditKind.
Result<AuthoredCommand> author_set_stock_graph_edits(const model::Document& doc, u64 asset,
                                                     std::vector<model::StockGraphEdit> next, std::string label);

}  // namespace echo::persist

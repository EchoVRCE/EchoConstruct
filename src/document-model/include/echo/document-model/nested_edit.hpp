#pragma once
// Whole-table edits of a component's nested CTables (registry::kFieldNestedBase): a table read as rows and
// written back as a NEW instance. Adding a row renumbers every later nested FieldId, so row edits come
// through here and the caller replaces the component; nothing edits a tail in place.

#include <echo_contracts.hpp>

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace echo::model {

struct NestedTable;
struct NestedRow {
    std::vector<std::pair<std::string, FieldValue>> leaves;
    std::vector<NestedTable>                        children;
    // appended: the row's own CMemBlocks (alignment, flags, bytes per block), carried as read.
    std::vector<FieldValue>                         blocks;
};
struct NestedTable {
    std::string            name;
    std::vector<NestedRow> rows;
    // appended: the stored header words (count, capacity, grow_chunk, alignment, flags) as read. Empty for
    // a table built by hand, which then keeps the words of the table it replaces.
    std::vector<FieldValue> header;
};

// Refuses an unknown table, a non-walking tail, or a tail of another system.
Result<NestedTable>       read_nested(const ComponentInstance&, std::string_view table);
// NEW instance: rows replaced (children included), count/capacity set (capacity = max(old, count)), tail
// re-flattened in NestedAccess walk order, every later nested FieldId renumbered. Never edits in place.
// A row given without its child tables or blocks takes their stored words from a complete sibling row.
Result<ComponentInstance> write_nested(const ComponentInstance&, const NestedTable&);

}  // namespace echo::model

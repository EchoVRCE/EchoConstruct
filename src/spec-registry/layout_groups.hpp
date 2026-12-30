#pragma once
// CR layout groups (FS_SEAMS1.md §7). Each K1b packet owns ONE group file
// (layouts_k1b_a.cpp, layouts_k1b_b.cpp, layouts_k1b_c.cpp), and that file is its whole registration:
// its tables, their child elements and its typed actor references. It edits nothing else in
// spec-registry. layouts.cpp appends every group after all other rows, in ordinal order.
//
// Registration is by a fixed entry point per file, not a static constructor: an object file in a static
// library that nothing references is never linked, so a self-registering constructor would silently drop
// its layouts. layout_groups.cpp calls each group function by name, which keeps every group in the link.
#include <deque>
#include <span>
#include <string_view>
#include <vector>

#include <echo/spec-registry/actor_refs.hpp>

#include "flat_table.hpp"

namespace echo::registry::detail {

struct LayoutGroup {
    std::string_view                 key;        // "k1b-a" ...
    u32                              ordinal{};  // append order; fixed per group (FS_SEAMS1.md §7)
    std::span<const FlatTableGroup>  parts;      // each part's nested-table indices are relative to its own child_elements
    std::span<const ActorRefDecl>    actor_refs; // the group's Sym fields that hold an actor nodeid
};

LayoutGroup layout_group_k1b_a() noexcept;   // layouts_k1b_a.cpp: 15 flat combat tables
LayoutGroup layout_group_k1b_b() noexcept;   // layouts_k1b_b.cpp: 6 presentation and sound tables
LayoutGroup layout_group_k1b_c() noexcept;   // layouts_k1b_c.cpp: ComponentLOD + BalanceSettings
LayoutGroup layout_group_kt() noexcept;      // layouts_kt.cpp: ActorLOD + SharedCanvasUI (KT exception)

std::span<const LayoutGroup> layout_groups() noexcept;   // ordinal order

// Where an appended part goes. The deques give the stable addresses the specs' spans point into.
struct FlatTableSink {
    std::vector<ElementSpec>&                elements;   // cr_elements()
    std::deque<std::vector<ChildTableSpec>>& children;   // re-based nested-table lists
    std::deque<ElementSpec>&                 records;    // each table's record, as its layout points at it
};
struct AppendedTable {
    const FlatTable*   table;
    u32                element;   // the record's index in `elements`
    const ElementSpec* record;    // in `records`
};
// Appends one part: its child elements, then one record per table. Every nested-table index, in the
// records AND in the child elements (a child element may hold its own table, e.g. ComponentLOD's
// SLOD -> SLODEntry), is re-based by elements.size() at entry. Returns the tables in order.
std::vector<AppendedTable> append_flat_part(const FlatTableGroup&, FlatTableSink);

}  // namespace echo::registry::detail

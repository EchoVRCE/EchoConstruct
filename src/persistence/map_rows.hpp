#pragma once
// Everything of a MapContent but its objects and resources, as named rows of bytes in their order: what
// map_changes.cpp compares and puts back.
#include <span>
#include <string>
#include <vector>

#include <echo/persistence/map_changes.hpp>

namespace echo::persist {

struct Row {
    std::string     key;
    std::vector<u8> bytes;
};
struct RowTable {
    ChangeArea       area{};
    std::vector<Row> rows;   // keys are unique
};

// One table per row area, always in the same order.
Result<std::vector<RowTable>> rows_of(const MapContent&);
// Replaces everything rows_of reads. The lights name their objects by nodeid, so the objects must be in place.
Status set_rows(MapContent&, std::span<const RowTable>);

}  // namespace echo::persist

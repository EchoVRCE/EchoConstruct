#pragma once

// The grab rows a physics object had when Grabbable went off. They ride on its actor-table row
// (registry::kFieldParkedGrab), so they are saved with the project, travel with undo and copies,
// and Grabbable on puts back exactly these rows and the tables their leaving emptied.

#include <optional>
#include <span>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::persist {

// The state of a table the rows left. A withdrawn table left the level with them.
struct ParkedTable {
    model::Resource state;
    bool            withdrawn{};
    u64             space_key{};   // the table's component-space declaration, 0 when it has none
    std::size_t     space_at{};    // and where in the space that declaration stood
};

struct ParkedRows {
    ActorNameHash                         owner{};   // the nodeid the rows named as their actor
    std::vector<model::ComponentInstance> rows;      // as they left, slots included
    std::vector<ParkedTable>              tables;
};

// nullopt when a table state has a body the project format cannot hold.
std::optional<std::vector<u8>> encode_parked_rows(const ParkedRows&);
std::optional<ParkedRows>      decode_parked_rows(std::span<const u8>);

}  // namespace echo::persist

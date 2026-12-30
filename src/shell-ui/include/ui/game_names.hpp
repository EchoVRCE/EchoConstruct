#pragma once

#include <memory>

#include <echo/foundation/id_name.hpp>

namespace echo::ui {

class NameTable;

// The game's names as an IdNameSource: NameTable::lookup and unconfirmed() on an immutable table, a pure read. Built
// on the main thread, read on any thread. It holds the shared_ptr, so the table outlives every job that uses it.
std::shared_ptr<const foundation::IdNameSource> game_name_source(std::shared_ptr<const NameTable> names);

}  // namespace echo::ui

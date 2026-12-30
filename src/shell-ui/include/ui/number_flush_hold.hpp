#pragma once

#include <cstddef>

namespace echo::ui {

// While any hold is alive, flush_unnamed_numbers() leaves pending numbers pending. A reply named across several frames
// keeps one, so a pending id reads the same in every slice of it; the first flush after the last hold ends writes them.
class NumberFlushHold {
public:
    NumberFlushHold() noexcept;
    ~NumberFlushHold();
    NumberFlushHold(const NumberFlushHold&)            = delete;
    NumberFlushHold& operator=(const NumberFlushHold&) = delete;
};

// The numbers queued for a flush and not yet written, in both tables.
std::size_t pending_unnamed_numbers();

}  // namespace echo::ui

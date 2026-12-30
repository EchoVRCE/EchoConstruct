#pragma once
#include <cstdint>

namespace echo::shell {

// Counts the heap allocations made on the calling thread between begin and end: every operator new in the editor
// (alloc_counter.cpp replaces them) and ImGui's own allocator. The selftests bracket steady frames with it and expect 0.
void          alloc_count_begin();
std::uint64_t alloc_count_end();
std::uint64_t alloc_count_peek();   // the count so far; differences bracket part of a counted span

}  // namespace echo::shell

#pragma once
#include <cstddef>

// Buffers that hold secret material, so the crash handler can leave them out of minidumps (CDN_UPLOAD_DESIGN M6).
// A holder registers the buffer BEFORE writing the secret into it and wipes it BEFORE removing it, so a range that
// is mid-add or mid-remove when a dump is written holds no secret and may safely be missed.
namespace echo::secret_ranges {

inline constexpr int kSlots = 64;

int  add(const void* p, std::size_t n) noexcept;   // slot index, or -1 when full; lock-free (atomic slots)
void remove(int slot) noexcept;                    // ignores -1 and out-of-range slots
// For the crash handler only: no locks, no allocation; calls f for every live range.
void for_each(void (*f)(const void* p, std::size_t n, void* ctx), void* ctx) noexcept;

}  // namespace echo::secret_ranges

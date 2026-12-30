#pragma once

#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>

namespace echo::render {

// A root SRV carries no size, so an index past the bound buffer reads whatever memory follows it:
// a software adapter faults, a hardware one page-faults. Every range a pass may read is checked on
// the CPU before the work is submitted.
struct BoundRange {
    std::string_view what;
    std::uint64_t    needed_bytes;
    std::uint64_t    bound_bytes;
    std::string_view unit = "bytes";   // what needed and bound count: a descriptor table counts written slots
};

// The first range a shader could read past, as a sentence; empty when every range fits.
inline std::string first_overrun(std::span<const BoundRange> ranges) {
    for (const BoundRange& r : ranges) {
        if (r.needed_bytes <= r.bound_bytes) continue;
        char line[256];
        std::snprintf(line, sizeof line, "%.*s needs %llu %.*s but only %llu are bound; the work was not submitted.",
                      static_cast<int>(r.what.size()), r.what.data(), static_cast<unsigned long long>(r.needed_bytes),
                      static_cast<int>(r.unit.size()), r.unit.data(), static_cast<unsigned long long>(r.bound_bytes));
        return line;
    }
    return {};
}

// The first heap slot below `count` that no view writer reached, or `count` when every one was written.
// A slot nobody wrote holds whatever bytes the heap was created with, and the adapter reads it as a view.
inline std::size_t first_unwritten_slot(std::span<const std::uint8_t> written, std::size_t count) {
    for (std::size_t slot = 0; slot < count; ++slot) {
        if (slot >= written.size() || written[slot] == 0) return slot;
    }
    return count;
}

// Why a frame must not be submitted, as a code and a plain sentence; an empty message lets it through.
struct FrameRefusal {
    std::string_view code;
    std::string      message;
};

// Checked before every scene frame: a range read past its buffer, or a bound descriptor slot no writer reached.
inline FrameRefusal frame_binding_refusal(std::span<const BoundRange> ranges, std::span<const std::uint8_t> written,
                                          std::size_t bound_slots) {
    const std::string overrun = first_overrun(ranges);
    if (!overrun.empty()) return {"RND.FRAME.RANGE", "A scene shader would read past a bound buffer: " + overrun};
    const std::size_t slot = first_unwritten_slot(written, bound_slots);
    if (slot < bound_slots) {
        return {"RND.FRAME.SLOTS", "Descriptor slot " + std::to_string(slot)
                                       + " is bound but no view was ever written to it; the frame was not submitted."};
    }
    return {};
}

}  // namespace echo::render

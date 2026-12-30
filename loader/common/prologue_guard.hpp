#pragma once

// S4 prologue guard. The mount DLL must call verify_prologues() BEFORE patching anything and refuse
// to install on any mismatch, so an unrecognised echovr build is never patched blind.
//
// Both the byte source and the table are injected. The byte source, so the same comparison runs in
// both places it has to run: against the live mapped module inside the DLL, and against the pinned
// file on disk in the offline test -- a guard proven only against a file it never reads at runtime
// would prove nothing about the runtime path. The table, so the test can flip an expected byte and
// show the guard refusing, which is the only evidence that the comparison is live.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "prologue_guards.hpp"

namespace echo::loader {

struct GuardFailure {
    std::uint32_t rva{};
    const char*   symbol{};
    bool          unreadable{};
    std::size_t   offset{};    // first differing byte; meaningless when unreadable
    std::uint8_t  expected{};
    std::uint8_t  actual{};
};

// A MinHook-style detour another module put on a pinned prologue: a jmp rel32 over the first 5 bytes,
// the other bytes stock. Returns where the jmp lands, or 0 when `actual` is not that. The guard still
// refuses such a site; this only lets the refusal say who got there first.
inline std::uintptr_t foreign_detour_target(std::uintptr_t module_base, std::uint32_t rva,
                                            std::span<const std::uint8_t, kPrologueBytes> actual,
                                            std::span<const std::uint8_t, kPrologueBytes> expected) noexcept {
    constexpr std::size_t kJmpBytes = 5;
    if (actual[0] != 0xE9 || expected[0] == 0xE9) return 0;
    for (std::size_t i = kJmpBytes; i < kPrologueBytes; ++i) {
        if (actual[i] != expected[i]) return 0;
    }
    const std::uint32_t raw = static_cast<std::uint32_t>(actual[1]) | (static_cast<std::uint32_t>(actual[2]) << 8) |
                              (static_cast<std::uint32_t>(actual[3]) << 16) | (static_cast<std::uint32_t>(actual[4]) << 24);
    const auto rel = static_cast<std::intptr_t>(static_cast<std::int32_t>(raw));
    return module_base + rva + kJmpBytes + static_cast<std::uintptr_t>(rel);
}

// True only when every entry in `table` matches. Populates `failures` with each entry that did not.
inline bool verify_prologues(const ByteSource& src, std::vector<GuardFailure>& failures,
                             std::span<const PrologueGuard> table = kPrologueGuards) {
    failures.clear();
    for (const PrologueGuard& g : table) {
        std::array<std::uint8_t, kPrologueBytes> actual{};
        if (!src.read(g.rva, actual.data(), actual.size())) {
            failures.push_back(GuardFailure{g.rva, g.symbol, true, 0, 0, 0});
            continue;
        }
        for (std::size_t i = 0; i < actual.size(); ++i) {
            if (actual[i] != g.expected[i]) {
                failures.push_back(GuardFailure{g.rva, g.symbol, false, i, g.expected[i], actual[i]});
                break;
            }
        }
    }
    return failures.empty();
}

}  // namespace echo::loader

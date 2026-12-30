// S4: verify these bytes at each hooked RVA before patching; REFUSE to install on mismatch.
// The bytes live in hook_sites.hpp; every guard here and in the plugin is built from that table.

#pragma once

#include <array>
#include <cstdint>

#include "hook_sites.hpp"

namespace echo::loader {

struct PrologueGuard {
    std::uint32_t rva;
    const char*   symbol;
    bool          hooked;
    std::array<std::uint8_t, kPrologueBytes> expected;
};

consteval PrologueGuard prologue_guard(std::uint32_t rva, bool hooked) {
    const HookSite& s = hook_site(rva);
    if (s.len != kPrologueBytes) throw "a prologue guard covers kPrologueBytes";
    return PrologueGuard{s.rva, s.name, hooked, s.bytes};
}

inline constexpr std::array<PrologueGuard, 4> kPrologueGuards{{
    prologue_guard(0xE15E0u, true),     // FileOpen
    prologue_guard(0xE0CD0u, true),     // FileExists
    prologue_guard(0x4FE050u, true),    // CncaGameSpace::Load
    prologue_guard(0xFA1680u, false),   // AddManifestPackage
}};

}  // namespace echo::loader

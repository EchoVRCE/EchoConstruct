#pragma once

// Raises the engine's CStackAllocator capacities before any allocator exists, when an installed
// map's manifest asks for it. Runs from DllMain under the loader
// lock: reads, VirtualProtect and memcpy only.
//
// plan() is pure: it reads the image through a ByteSource and decides every byte to write, so the
// host test drives exactly the decision the DLL makes. apply() writes a plan into a mapped image.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "map_manifest.hpp"
#include "prologue_guard.hpp"

namespace echo::maploader::limits {

struct MapRequest {
    std::string              map;    // file name, for the log
    EngineLimitsRequest      request;
    std::vector<std::string> notes;  // the manifest's ignored entries
};

struct Write {
    std::uint32_t             rva;
    std::vector<std::uint8_t> bytes;
    std::vector<std::uint8_t> original;
    bool                      code;
    const char*               name;
};

enum class Outcome { Stock, Disabled, Late, Refused, Apply };

struct Plan {
    Outcome                  outcome = Outcome::Stock;
    std::vector<Write>       writes;
    std::vector<std::string> lines;     // the decision; every line starts with "loader.limits."
    std::vector<std::string> applied;   // logged only once apply() has written every entry
};

// `env` is the value of ECHOMAPS_LIMITS; "stock" in any case, spaces trimmed, disables the raise.
Plan plan(const std::vector<MapRequest>& maps, const loader::ByteSource& image, std::string_view env);

// Writes every entry or none: a failed VirtualProtect restores what was already written. Returns
// false with a sentence in `error` on failure. A page whose protection could not be put back after
// its write adds a line to `warnings`; the write stands.
bool apply(const Plan& plan, std::uintptr_t image_base, std::string& error, std::vector<std::string>& warnings);

}  // namespace echo::maploader::limits

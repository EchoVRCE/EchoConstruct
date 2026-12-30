#pragma once

// The step programs of the installed maps (docs/formats/client_script.md): checked by loader/script-check, worked out by
// loader/script-host, kept here until the game loads the script. The game then gets this DLL as the script's module, and
// its setup_bindings leads to the host.

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>

namespace script_host {
struct Program;
}

namespace echo::maploader {

inline constexpr std::uint64_t kLargestProgram = 2u << 20;   // docs/formats/client_script.md, limits

class MapPrograms {
public:
    MapPrograms();
    ~MapPrograms();
    MapPrograms(const MapPrograms&) = delete;
    MapPrograms& operator=(const MapPrograms&) = delete;

    // Checks a map's program and makes it ready. False: refused, and `why` says it in one sentence.
    bool prepare(std::size_t map, std::uint64_t script, std::span<const std::uint8_t> file, std::string& why);

    // The game loads the script now: this map's program answers for it, no longer another map's. False when it can't.
    bool serve(std::size_t map, std::uint64_t script);

    // What the game loads for a program: the DLL this code is in. Nothing when Windows can't name it.
    static std::optional<std::wstring> module_path();

private:
    using Key = std::pair<std::size_t, std::uint64_t>;

    std::mutex                                       mutex_;
    std::map<Key, std::unique_ptr<script_host::Program>> ready_;
    std::map<std::uint64_t, std::size_t>             served_;        // script -> the map whose program the host has
    std::map<std::size_t, std::uint64_t>             memory_used_;   // by map
};

}  // namespace echo::maploader

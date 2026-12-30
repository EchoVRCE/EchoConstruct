// The loader's own checker, asked about the Quest game: what it refuses here, the headset refuses too.
#include <echo/quest/steps_script.hpp>

#include <cstdint>
#include <cstdlib>
#include <string_view>

#include "../../loader/script-check/client_script.h"

namespace echo::quest {

bool scripts_as_programs() {
    static const bool on = [] {
        const char* value = std::getenv("ECHO_QUEST_SCRIPT_PROGRAMS");
        return value != nullptr && std::string_view(value) == "1";
    }();
    return on;
}

std::string quest_program_refusal(std::span<const u8> program) {
    constexpr uint32_t             kQuest = 1;
    constexpr uint64_t             kMostMemory = 4ull << 20;   // the loader's limit for one script
    const client_script_limits     limits{kQuest, 0, kMostMemory, kMostMemory};
    char                           why[512]{};
    const client_script_program*   opened = client_script_open(program.data(), program.size(), &limits, why, sizeof why);
    client_script_close(opened);
    if (opened != nullptr) return {};
    std::string                refusal = why[0] != '\0' ? why : "The script program can't be read.";
    constexpr std::string_view kThisGame = "in this version of the game";
    if (const std::size_t at = refusal.find(kThisGame); at != std::string::npos) refusal.replace(at, kThisGame.size(), "in the Quest game");
    return refusal;
}

}  // namespace echo::quest

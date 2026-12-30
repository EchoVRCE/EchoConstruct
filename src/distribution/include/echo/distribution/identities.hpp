#pragma once
// SCRIPTING_V3 §7.1 (M1): the gametypes the game knows (data/modes/identities.tsv), what a typed one is, and
// the launch line a chosen one gives.

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::dist {

struct Identity {
    std::string           gametype;   // "echo_arena_private"
    std::string           family;     // "arena", "combat" or "social"
    std::string           variant;    // "private"
    std::string           label;      // "Arena - Private"
    std::string           rules_files;
    std::string           source;
};

// Refuses a missing header, a row without every column or a source, an invalid or repeated gametype, and an
// unknown family.
Result<std::vector<Identity>> parse_identities(std::string_view tsv);

// Known: a row of the table. Novel: a legal name the table lacks (the game treats it as none of arena, combat
// or social). Invalid: not [A-Za-z0-9_.]{1,63}, which the map file refuses.
enum class GametypeClass : u8 { Known, Novel, Invalid };
GametypeClass   classify_gametype(std::span<const Identity>, std::string_view gametype);
const Identity* find_identity(std::span<const Identity>, std::string_view gametype);

// The -gametype Play launches with and the map file lists first: the stored one, else the family's public one.
std::string effective_gametype(std::string_view family_gametype, std::string_view stored);

// Exactly the arguments Play gives the game for `map` and `gametype` (launch_arguments of the same request).
std::string launch_command(std::string_view map, std::string_view gametype);

}  // namespace echo::dist

#pragma once
// The Quest twin of script_rekey.hpp: a stock script that holds its level's name hash, re-pointed to the name the map
// was saved under. arm64 code builds the hash from move-immediate instructions, or compares against a constant table;
// only those bytes are rewritten.
#include <echo_contracts.hpp>

#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace echo::quest {

using HashRenames = std::vector<std::pair<u64, u64>>;   // old -> new, one row per old hash

// What the PC export re-keyed: the immediates `shipped` holds another value in than `stock`. nullopt when the two
// differ anywhere else, or one hash was given two names.
std::optional<HashRenames> renamed_immediates(std::span<const u8> stock_dll, std::span<const u8> shipped_dll);

// The module with every use of each old hash replaced. Refuses QUEST.SCRIPT.REKEY, changing nothing, when a use cannot
// be rewritten in place, or when the module does not use one of them at all.
Result<std::vector<u8>> rekey_arm64(std::vector<u8> elf, std::span<const std::pair<u64, u64>> renames, std::string_view subject);

// Refuses unless `after` holds each new hash wherever `before` holds the old one, holds no old hash, and differs in
// nothing else.
Status check_rekeyed_arm64(std::span<const u8> before, std::span<const u8> after, std::span<const std::pair<u64, u64>> renames,
                           std::string_view subject);

}  // namespace echo::quest

#pragma once

// Carrying the level files import does not decode. See document-model/carried.hpp.

#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/document-model/carried.hpp>

namespace echo::importers {

// Every offset at which `bytes` holds `level_hash` as a little-endian u64, at any alignment. This
// byte search is the whole census: it is what an exported copy is scanned with too, so "re-keyed"
// and "no stale reference left" are measured by the same function.
std::vector<u32> find_level_hash(std::span<const u8> bytes, u64 level_hash);

// Every offset at which `bytes` spells `level_name`, ignoring ASCII case.
std::vector<u32> find_level_name(std::span<const u8> bytes, std::string_view level_name);

// Why an edit makes a carried type wrong, and which packet derives it; empty when no edit op is
// known to invalidate it.
std::string stale_on_edit(std::string_view type_name);

// What a carried type drives in game and which edits make it wrong (VAL.CARRIED.STALE). None, with no
// trigger, for a type no edit invalidates.
model::CarriedRule carried_rule(std::string_view type_name);

// Reads one of the level's files and describes it as a carried file: sha256, size and the census
// offsets of its own and its parent's hash (none for a root level). Refuses a file that spells the
// level's name, because a name cannot be re-keyed in place.
Result<model::CarriedFile> carry_file(const std::filesystem::path& corpus_root,
                                      const std::filesystem::path& locator,
                                      std::string_view type_name, std::string_view level_name,
                                      std::string_view parent_name);

// The kinds the editor cannot edit yet, one line each, for the UI to list rather than hide.
std::vector<std::string> not_yet_editable(const model::CarriedSet&);

}  // namespace echo::importers

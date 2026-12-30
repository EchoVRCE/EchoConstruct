#pragma once

// Carried-file references: hashing, the on-disk form a project stores instead of the bytes, and
// resolving a reference back to verified bytes from the corpus.

#include <filesystem>
#include <span>
#include <string>
#include <vector>

#include <echo/document-model/carried.hpp>

namespace echo::persist {

Result<model::Sha256> sha256(std::span<const u8> bytes);
std::string           sha256_hex(const model::Sha256&);

// One line per file, text, stable across builds: the project stores this, never the bytes.
Result<std::string>        encode_carried(const model::CarriedSet&);
Result<model::CarriedSet>  decode_carried(std::string_view text, bool from_this_pc = false);

// Reads each file from `corpus_root / locator` and checks its size and sha256. A missing or changed
// file refuses the whole set, naming the file: an export must not ship without one of its files.
Result<std::vector<model::CarriedBlob>> resolve_carried(const model::CarriedSet&,
                                                        const std::filesystem::path& corpus_root);

}  // namespace echo::persist

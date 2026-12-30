#pragma once
// The extract RowSource with what the export context also needs from the same folder walk: every row's key and
// size, and a fingerprint of the listing (paths, sizes, write times), so a changed extract rebuilds the cache.
#include <array>
#include <filesystem>
#include <memory>
#include <vector>

#include <echo/distribution/stock_index.hpp>
#include <echo/quest/row_source.hpp>

namespace echo::quest::detail {

struct ExtractRows {
    std::unique_ptr<RowSource>      rows;
    std::vector<dist::StockKeySize> keys;          // first manifest wins on a repeated key, as reads do
    std::array<u8, 32>              fingerprint{};
};

// `extract` holds manifest folders (16 hex digits each), or is one manifest folder itself. The main stock manifest
// is read first, then the others by name. Refuses QUEST.CORPUS.MISSING.
Result<ExtractRows> open_extract_rows(const std::filesystem::path& extract, platform::Platform);

// Orders manifest folders as every extract reader must: the main stock manifest first, then the others by path, so a
// key in two manifests resolves to the main manifest's file.
void sort_manifests_main_first(std::vector<std::filesystem::path>& manifests);

// A file stem or folder name as a key: "0x" + hex digits is the raw value, any other stem is rad_hash(stem).
u64 key_of_stem(std::string_view stem);

}  // namespace echo::quest::detail

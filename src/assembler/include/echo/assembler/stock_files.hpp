#pragma once
#include <functional>
#include <vector>

#include <echo/foundation/primitives.hpp>

namespace echo {

// The game's own files by type hash and key: where the export reads the stock bases its material edits
// lower over and the model headers its visibility bounds come from. False when the file is absent.
using StockFileFetch = std::function<bool(u64 type, u64 name, std::vector<u8>& out)>;

}  // namespace echo

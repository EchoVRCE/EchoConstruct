#pragma once
// The Quest game's files read where they are, in the packages a headset copy brings (CDN_DESIGN 10.4 E4). Putting a
// Quest map online compares every file of it with them; nothing is unpacked and nothing is written.
#include <functional>
#include <memory>

#include <echo/distribution/stock_index.hpp>
#include <echo/quest/platform_corpus.hpp>

namespace echo::quest {

inline constexpr std::string_view kStockReadStopped = "QUEST.STOCK_READ_STOPPED";

// Told how much of the game was read, 0 to 1, from any thread; false stops the reading (kStockReadStopped).
using StockReadProgress = std::function<bool(float)>;

// The stock list of `corpus`, whose manifests are the game's own (QuestExportContext::quest_corpus). The main manifest's
// rows are the index's first slot and every other manifest's the second, as an extract's folders are.
Result<dist::StockIndex> quest_stock_index(std::shared_ptr<const PlatformCorpus> corpus, StockReadProgress progress = {});

}  // namespace echo::quest

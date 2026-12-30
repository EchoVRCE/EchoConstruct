#pragma once
// The .nevrmap writer's view of the stock game (nevrmap::StockFacts), answered from the editor's StockIndex.

#include <memory>

#include <echo/distribution/nevrmap_writer.hpp>
#include <echo/distribution/stock_index.hpp>

namespace echo::ui {

// What the package is for: a LocalTest package stays on this PC (Test as CDN map), a Publish package is uploaded.
// Both get the same checks, E0-R3's 4 KiB block index included (nevrmap::IndexStockFacts).
enum class StockFactsUse : u8 { LocalTest, Publish };

// Refused when the stock hashes cannot be built (stock_hashes()'s reason). `stock` must outlive the result. Only the
// test-only switch perf::mutant("publish-unready") (local_maps_tests) lets unready facts through.
Result<std::unique_ptr<nevrmap::StockFacts>> make_editor_stock_facts(const dist::StockIndex& stock, StockFactsUse);

}  // namespace echo::ui

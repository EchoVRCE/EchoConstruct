#include <ui/editor_stock_facts.hpp>

#include <utility>

#include <echo/distribution/stock_facts.hpp>
#include <echo/foundation/work_counters.hpp>

namespace echo::ui {

Result<std::unique_ptr<nevrmap::StockFacts>> make_editor_stock_facts(const dist::StockIndex& stock, StockFactsUse) {
    using Out = std::unique_ptr<nevrmap::StockFacts>;
    auto        facts = std::make_unique<nevrmap::IndexStockFacts>(stock);
    const Status ready = facts->ready();
    if (!ready.ok() && !perf::mutant("publish-unready")) return Result<Out>(std::vector<Diagnostic>(ready.diagnostics().begin(), ready.diagnostics().end()));
    return Result<Out>(Out(std::move(facts)));
}

}  // namespace echo::ui

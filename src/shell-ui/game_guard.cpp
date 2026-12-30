#include <ui/game_guard.hpp>

#include <mutex>
#include <utility>
#include <vector>

#include <echo/distribution/stock_facts.hpp>
#include <echo/foundation/app_data.hpp>
#include <echo/platform/platform.hpp>
#include <ui/editor_stock_facts.hpp>

namespace echo::ui {
namespace {

namespace fs = std::filesystem;
using Kept = std::shared_ptr<const GameGuard>;

std::mutex g_busy;
fs::path   g_kept_for;
Kept       g_kept;

template <class T>
Result<Kept> failed(const Result<T>& from) {
    return Result<Kept>(std::vector<Diagnostic>(from.diagnostics().begin(), from.diagnostics().end()));
}

Result<Kept> make_guard(const fs::path& corpus, const fs::path& hash_cache, std::shared_ptr<dist::HashProgress> progress) {
    auto guard = std::make_shared<GameGuard>();
    Result<dist::StockIndex> index = dist::StockIndex::load(corpus.parent_path(), platform::Platform::Win10);
    if (!index.has_value()) return failed(index);
    guard->index = std::move(index.value());
    if (!hash_cache.empty()) guard->index->use_hash_cache(hash_cache);
    if (progress) guard->index->follow_hashing(std::move(progress));
    Result<std::unique_ptr<nevrmap::StockFacts>> facts = make_editor_stock_facts(*guard->index, StockFactsUse::Publish);
    if (!facts.has_value()) return failed(facts);
    guard->facts = std::move(facts.value());
    Result<std::unique_ptr<publish::StockList>> stock = publish::stock_list_of(static_cast<const nevrmap::IndexStockFacts&>(*guard->facts));
    if (!stock.has_value()) return failed(stock);
    guard->stock = std::move(stock.value());
    return Result<Kept>(Kept(std::move(guard)));
}

}  // namespace

fs::path game_hashes_file() { return echo::app_data_root() / "changes_hashes.ecsh2"; }

Result<Kept> kept_game_guard(const fs::path& corpus, const fs::path& hash_cache, std::shared_ptr<dist::HashProgress> progress) {
    const std::lock_guard lock(g_busy);
    if (g_kept != nullptr && g_kept_for == corpus) return Result<Kept>(Kept(g_kept));
    Result<Kept> made = make_guard(corpus, hash_cache, std::move(progress));
    if (made.has_value()) {
        g_kept = made.value();
        g_kept_for = corpus;
    }
    return made;
}

bool game_guard_is_kept(const fs::path& corpus) {
    const std::unique_lock lock(g_busy, std::try_to_lock);
    return lock.owns_lock() && g_kept != nullptr && g_kept_for == corpus;
}

}  // namespace echo::ui

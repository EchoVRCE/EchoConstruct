#include <echo/distribution/stock_facts.hpp>

#include <algorithm>

namespace echo::nevrmap {

IndexStockFacts::IndexStockFacts(const dist::StockIndex& stock) : stock_(stock) {
    if (const dist::StockHashes* lists = hashes()) {
        for (const dist::StockScript& script : lists->scripts) scripts_.push_back(script.hash);
    } else {
        scripts_ = stock_.stock_script_hashes();
    }
}

const dist::StockHashes* IndexStockFacts::hashes() const {
    const Result<dist::StockHashes>& lists = stock_.stock_hashes();
    return lists.has_value() ? &lists.value() : nullptr;
}

Status IndexStockFacts::ready() const {
    const Result<dist::StockHashes>& lists = stock_.stock_hashes();
    if (lists.has_value()) return {};
    return Status(std::vector<Diagnostic>(lists.diagnostics().begin(), lists.diagnostics().end()));
}

// The hashed list when there is one: it leaves out scripts under kStockBytesMinSize, as the publisher's copy does.
bool IndexStockFacts::is_stock_script(u64 asset) const {
    const dist::StockHashes* lists = hashes();
    return lists != nullptr ? lists->is_stock_script(asset) : stock_.is_stock_script(asset);
}

std::optional<dist::BlockHit> IndexStockFacts::find_stock_block_at(std::span<const u8> bytes) const {
    const dist::StockHashes* lists = hashes();
    if (lists == nullptr) return dist::BlockHit{0, dist::kUnlistedResource};
    return lists->find_stock_block(bytes);
}

std::optional<u64> IndexStockFacts::find_stock_block(std::span<const u8> bytes) const {
    const std::optional<dist::BlockHit> hit = find_stock_block_at(bytes);
    if (!hit) return std::nullopt;
    const dist::StockHashes* lists = hashes();
    return lists != nullptr ? lists->resource_name(hit->resource) : u64{0};
}

bool IndexStockFacts::contains(u64 type, u64 name) const { return stock_.contains(type, name); }

Result<bool> IndexStockFacts::same_bytes(u64 type, u64 name, std::span<const u8> bytes) const { return stock_.same_bytes(type, name, bytes); }

bool IndexStockFacts::contains_bytes_sha256(const Sha256& sha256) const { return stock_.contains_bytes_sha256(sha256); }

std::span<const u64> IndexStockFacts::stock_scripts() const { return scripts_; }

std::optional<Sha256> IndexStockFacts::stock_script_sha256(u64 asset) const {
    const dist::StockHashes* lists = hashes();
    if (lists == nullptr) return std::nullopt;
    const auto script = std::ranges::lower_bound(lists->scripts, asset, {}, &dist::StockScript::hash);
    if (script == lists->scripts.end() || script->hash != asset) return std::nullopt;
    return script->file_sha256;
}

std::optional<u64> IndexStockFacts::stock_parent(u64 level) const { return stock_.stock_parent(level); }

Result<std::vector<u8>> IndexStockFacts::stock_bytes(u64 type, u64 name) const { return stock_.bytes_of(type, name); }

Result<std::vector<u8>> IndexStockFacts::stock_script_bytes(u64 asset) const { return stock_.script_bytes(asset); }

}  // namespace echo::nevrmap

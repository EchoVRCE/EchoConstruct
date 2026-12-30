#include <echo/foundation/primitives.hpp>
#include <algorithm>
#include <utility>
#include <echo/distribution/stock_facts.hpp>
#include "publish_internal.hpp"

namespace echo::publish {
namespace {

std::vector<Sha256> sorted(std::vector<Sha256> shas) {
    std::sort(shas.begin(), shas.end());
    return shas;
}

class HashesStockList final : public StockList {
public:
    explicit HashesStockList(dist::StockHashes hashes) : hashes_(std::move(hashes)) {
        std::vector<Sha256> files;
        files.reserve(hashes_.scripts.size());
        for (const dist::StockScript& script : hashes_.scripts) files.push_back(script.file_sha256);
        script_files_ = sorted(std::move(files));
    }
    bool has_key(u64 type, u64 name) const override { return hashes_.contains(type, name); }
    bool has_bytes(const Sha256& sha) const override { return hashes_.contains_bytes_sha256(sha); }
    bool has_script_hash(u64 hash) const override { return hashes_.is_stock_script(hash); }
    bool has_script_file(const Sha256& sha) const override { return std::binary_search(script_files_.begin(), script_files_.end(), sha); }
    std::optional<u64> find_stock_block(std::span<const u8> bytes) const override {
        const std::optional<dist::BlockHit> hit = hashes_.find_stock_block(bytes);
        if (!hit) return std::nullopt;
        return hashes_.resource_name(hit->resource);
    }

private:
    dist::StockHashes   hashes_;
    std::vector<Sha256> script_files_;
};

class FactsStockList final : public StockList {
public:
    explicit FactsStockList(const nevrmap::IndexStockFacts& facts) : facts_(facts) {
        std::vector<Sha256> files;
        for (const u64 script : facts_.stock_scripts()) {
            if (const std::optional<Sha256> sha = facts_.stock_script_sha256(script)) files.push_back(*sha);
        }
        script_files_ = sorted(std::move(files));
    }
    bool has_key(u64 type, u64 name) const override { return facts_.contains(type, name); }
    bool has_bytes(const Sha256& sha) const override { return facts_.contains_bytes_sha256(sha); }
    bool has_script_hash(u64 hash) const override { return facts_.is_stock_script(hash); }
    bool has_script_file(const Sha256& sha) const override { return std::binary_search(script_files_.begin(), script_files_.end(), sha); }
    std::optional<u64> find_stock_block(std::span<const u8> bytes) const override { return facts_.find_stock_block(bytes); }

private:
    const nevrmap::IndexStockFacts& facts_;
    std::vector<Sha256>             script_files_;
};

}  // namespace

Result<std::unique_ptr<StockList>> load_stock_list(const std::filesystem::path& path) {
    Result<dist::StockHashes> hashes = dist::read_stock_hashes(path);
    if (!hashes.has_value()) return detail::carry<std::unique_ptr<StockList>>(hashes.diagnostics());
    if (hashes.value().blocks.empty()) {
        return detail::fail<std::unique_ptr<StockList>>(
            "PUBLISH.STOCK_UNAVAILABLE",
            "The stock hash list has no block index (an ECSH1 file), so a copied run of a game file would go unchecked. "
            "Write the list again with this editor (ECSH2).",
            echo::path_utf8(path));
    }
    return std::unique_ptr<StockList>(std::make_unique<HashesStockList>(std::move(hashes.value())));
}

Result<std::unique_ptr<StockList>> stock_list_of(const nevrmap::IndexStockFacts& facts) {
    // While refused, IndexStockFacts answers "stock" for any bytes; say why instead of refusing every member.
    if (const Status ready = facts.ready(); !ready.ok()) return detail::carry<std::unique_ptr<StockList>>(ready.diagnostics());
    return std::unique_ptr<StockList>(std::make_unique<FactsStockList>(facts));
}

}  // namespace echo::publish

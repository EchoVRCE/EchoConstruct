#pragma once
// The editor's StockIndex as the StockFacts the .nevrmap writers ask (CDN_DESIGN 5.4, E0-R3): for E1's PC export,
// E4's Quest export (an index loaded from the Quest extract) and E6's local test package. One index answers every
// question, so the whole-file checks and the block check agree on what is stock. The publisher (E2), which has no
// corpus, asks the same three questions of an ECSH2 list: dist::StockHashes::contains_bytes_sha256,
// is_stock_script and find_stock_block.
#include <optional>
#include <span>
#include <vector>

#include <echo/distribution/nevrmap_writer.hpp>
#include <echo/distribution/stock_index.hpp>

namespace echo::nevrmap {

class IndexStockFacts final : public StockFacts {
public:
    // Holds `stock` by reference, so it must outlive this. Building it hashes the corpus once per index (or reads the
    // index's hash cache).
    explicit IndexStockFacts(const dist::StockIndex& stock);

    // Why the hash lists could not be built (a game file missing from the corpus, or unreadable); ok when they were.
    // While refused, contains_bytes_sha256 and find_stock_block answer "stock" for any bytes, so an export that does
    // not check this first refuses every authored asset rather than ship one unchecked.
    Status ready() const;
    bool   is_stock_script(u64 asset) const;
    // find_stock_block with where the block starts, for a finding. Its resource is a StockHashes::resource index
    // (kUnlistedResource while refused).
    std::optional<dist::BlockHit> find_stock_block_at(std::span<const u8> bytes) const;

    bool                    contains(u64 type, u64 name) const override;
    Result<bool>            same_bytes(u64 type, u64 name, std::span<const u8> bytes) const override;
    bool                    contains_bytes_sha256(const Sha256&) const override;
    std::span<const u64>    stock_scripts() const override;
    std::optional<Sha256>   stock_script_sha256(u64 asset) const override;
    std::optional<u64>      stock_parent(u64 level) const override;
    Result<std::vector<u8>> stock_bytes(u64 type, u64 name) const override;
    Result<std::vector<u8>> stock_script_bytes(u64 asset) const override;
    // The name hash of the stock file (StockHashes::resource_name) of the first stock block in `bytes`.
    std::optional<u64> find_stock_block(std::span<const u8> bytes) const override;

private:
    const dist::StockHashes* hashes() const;   // nullptr while refused

    const dist::StockIndex& stock_;
    std::vector<u64>        scripts_;   // ascending: the hashed list, or the install's listing while refused
};

}  // namespace echo::nevrmap

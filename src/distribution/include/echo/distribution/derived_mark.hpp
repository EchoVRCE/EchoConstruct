#pragma once
// CDN E5 -> E1/E4 (CDN_DESIGN 5.4; AUDIT4 D10): the export's view of a row Duplicate asset made from a stock asset.
// How such a row ships is nevrmap_rules.hpp's classify_shipped.
#include <array>
#include <string_view>

#include <echo/distribution/nevrmap_rules.hpp>
#include <echo/foundation/primitives.hpp>

namespace echo::nevrmap {

// Carried from model::Document::derived_marks by the editor's export call (the distribution layer cannot see the
// document). `type`/`name` is the stock source; `row_type`/`row_name` is the map-owned record the duplicate ships as.
struct StockMark {
    u64                type{}, name{};
    std::array<u8, 32> stock_sha256{};
    u64                row_type{}, row_name{};
    bool operator==(const StockMark&) const = default;
};

inline constexpr std::string_view kFindingDerivedRoute = "NEVRMAP.DERIVED_ROUTE";   // Info: the way a duplicate ships

}  // namespace echo::nevrmap

#pragma once

#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <echo/codecs/material_author.hpp>

namespace echo::codecs {

// The models the Document's movables (CInstanceModelCR) draw.
std::unordered_set<u64> movable_models(const model::Document&);

// FWR-185: the rows each material is drawn with by the stock movables: a movable binds its own model file's row, the
// same on every level. A made-unique copy draws its root's rows with its own copy materials.
std::unordered_map<u64, std::vector<std::pair<u64, u32>>> stock_movable_rows(const model::Document&, const StockFileRead&);

}  // namespace echo::codecs

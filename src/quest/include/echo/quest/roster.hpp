#pragma once

// Which PC levels have a Quest twin to start an export from (QUEST_PLAN §2.4). A level without a twin is
// not an error here: the twin is an optimization for stock-derived maps, and every other map takes the
// general export path.

#include <filesystem>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/distribution/stock_index.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/quest/quest_source.hpp>

namespace echo::quest {

class RowSource;

struct LevelTwin {
    std::string pc_level, quest_level, quest_parent;   // quest_parent is empty for a root level
};

class LevelRoster {
public:
    // A PC level X is twinned with the Quest level X_lowspec when the PC extract ships X, the Quest extract
    // ships X_lowspec, and the Quest extract ships X's roster parent (as P_lowspec, else as P). Level names
    // come from the Quest extract's load-list folder; a level whose parent Quest lacks gets a Warning and no
    // twin. `pc` must be loaded with the PC roster (StockIndex::load(extract, Win10)).
    static Result<LevelRoster> build(const dist::StockIndex& pc, const dist::StockIndex& quest,
                                     const std::filesystem::path& quest_extract);
    // The same over Quest rows, whose load lists have no stems: a list's level name comes from `level_names`
    // (production: roster_level_names()); a list it cannot name is skipped, as an unnamed "0x" stem is.
    static Result<LevelRoster> build(const dist::StockIndex& pc, const dist::StockIndex& quest, const RowSource& quest_rows,
                                     const NameOf& level_names);

    std::optional<LevelTwin>  twin(std::string_view pc_level) const;
    std::span<const LevelTwin> twins() const noexcept { return twins_; }

private:
    static Result<LevelRoster> from_names(const dist::StockIndex& pc, const std::set<std::string>& quest_names, const std::string& subject);
    std::vector<LevelTwin> twins_;   // sorted by pc_level
};

}  // namespace echo::quest

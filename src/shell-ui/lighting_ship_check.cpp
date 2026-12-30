// ui::check_shipped_lighting (LIGHTING-FIT-SHIP 4.7, 4.8): the shipped fits against a corpus, through the
// editor's own predicate and lookup. The first-run selftest and lighting_ship_tests --first-run call it.
#include <ui/derived_lighting.hpp>
#include <ui/lighting_derivation.hpp>

#include <map>
#include <set>

#include <echo/foundation/primitives.hpp>
#include <echo/persistence/project.hpp>

namespace echo::ui {

ShippedLightingReport check_shipped_lighting(const std::filesystem::path& corpus, const std::filesystem::path& roster,
                                             const bakes::LightAssignment& law) {
    ShippedLightingReport report;
    const Result<std::vector<persist::RosterEntry>> entries = persist::read_level_roster(roster);
    if (!entries.ok()) {
        report.failures.push_back("the roster " + echo::generic_path_utf8(roster) + " does not read");
        return report;
    }
    std::vector<std::pair<std::string, std::string>> levels;   // name, stock lightmap sha256
    std::set<std::string> seen;
    u32 with_lightmaps = 0;
    for (const persist::RosterEntry& e : entries.value()) {
        if (!seen.insert(e.name).second) continue;
        std::string sha = stock_lightmap_sha256(corpus, e.name);
        with_lightmaps += sha.empty() ? 0 : 1;
        levels.emplace_back(e.name, std::move(sha));
    }
    if (with_lightmaps == 0) report.failures.push_back("the corpus has 0 stock levels with lightmaps (" + echo::generic_path_utf8(corpus) + ")");

    const ShippedManifestState& state = shipped_fit_manifest();
    if (!state.manifest) report.failures.push_back("no shipped manifest (" + state.why + ")");
    if (!report.failures.empty()) return report;

    std::map<std::string, const FitManifestRow*> rows;
    for (const FitManifestRow& row : state.manifest->rows) rows.emplace(row.level, &row);
    const LawLoad law_load{law, LawLoad::Origin::Table, {}};
    std::vector<std::string> misses, wrong;
    for (const auto& [level, sha] : levels) {
        const auto it = rows.find(level);
        const FitManifestRow* row = it == rows.end() ? nullptr : it->second;
        if (sha.empty()) {
            ++report.without_lightmaps;
            if (row && row->outcome != "no_stock_lightmap")
                wrong.push_back(level + " has no stock lightmap in this corpus, but the manifest says " + row->outcome);
            continue;
        }
        if (!row) {
            wrong.push_back(level + " has a stock lightmap but no manifest row");
            continue;
        }
        const auto miss_text = [&] { return lighting_miss_text(classify_lighting_miss(state, law_load, level, sha), ""); };
        if (row->outcome == "fitted") {
            ++report.fitted;
            // What a new user gets: their cache is empty, so only the shipped tier counts.
            if (shipped_lighting(level, sha, law)) ++report.fitted_hit;
            else misses.push_back(level + " (" + miss_text() + ")");
        } else if (row->outcome == "solved") {
            ++report.solved;
            if (shipped_solved_lighting_file(level).path.empty())
                wrong.push_back(level + " is solved by its solved lighting file " + row->file + ", which does not ship");
        } else if (row->outcome == "refused") {
            ++report.refused;
            if (classify_lighting_miss(state, law_load, level, sha) != LightingMiss::CannotCalibrate)
                wrong.push_back(level + " is refused, but the editor says: " + miss_text());
        } else if (row->outcome == "unsolved") {
            ++report.unsolved;
            if (classify_lighting_miss(state, law_load, level, sha) != LightingMiss::NotSolvedAtBuild)
                wrong.push_back(level + " is unsolved, but the editor says: " + miss_text());
        } else {
            wrong.push_back(level + " has a stock lightmap, but the manifest calls it " + row->outcome);
        }
    }
    if (report.fitted_hit < report.fitted) {
        std::string line = std::to_string(report.fitted_hit) + " of " + std::to_string(report.fitted) + " fitted stock levels hit; missed:";
        for (const std::string& m : misses) line += " " + m;
        report.failures.push_back(std::move(line));
    }
    report.failures.insert(report.failures.end(), wrong.begin(), wrong.end());
    return report;
}

}  // namespace echo::ui

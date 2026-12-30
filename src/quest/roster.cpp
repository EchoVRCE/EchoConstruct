#include <echo/quest/roster.hpp>

#include <algorithm>
#include <set>
#include <unordered_map>

#include <echo/platform/platform.hpp>
#include <echo/quest/row_source.hpp>

namespace echo::quest {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view kLowspec = "_lowspec";

Diagnostic finding(Severity severity, std::string code, std::string message, std::string subject) {
    return {severity, std::move(code), std::move(message), std::move(subject), {}};
}

u64 hash_of(std::string_view name) { return static_cast<u64>(rad_hash(name)); }

std::string load_list_type(platform::Platform p) { return "carchiveresource" + std::string(platform::platform_suffix(p)); }

}  // namespace

Result<LevelRoster> LevelRoster::build(const dist::StockIndex& pc, const dist::StockIndex& quest, const fs::path& quest_extract) {
    const std::string quest_folder = load_list_type(platform::Platform::Android);
    const u64         quest_list = hash_of(quest_folder);

    std::set<std::string> names;   // the named load lists in every manifest folder of the Quest extract
    std::error_code       ec;
    for (const fs::directory_entry& manifest : fs::directory_iterator(quest_extract, ec)) {
        for (const fs::directory_entry& file : fs::directory_iterator(manifest.path() / quest_folder, ec)) {
            const std::string stem = path_utf8(file.path().stem());
            if (file.is_regular_file(ec) && !stem.starts_with("0x") && quest.contains(quest_list, hash_of(stem))) names.insert(stem);
        }
    }
    return from_names(pc, names, path_utf8(quest_extract));
}

Result<LevelRoster> LevelRoster::build(const dist::StockIndex& pc, const dist::StockIndex& quest, const RowSource& quest_rows,
                                       const NameOf& level_names) {
    const u64             quest_list = hash_of(load_list_type(platform::Platform::Android));
    std::set<std::string> names;
    for (u64 hash : quest_rows.names_of(quest_list)) {
        std::string name = level_names(hash);
        if (!name.empty() && quest.contains(quest_list, hash)) names.insert(std::move(name));
    }
    return from_names(pc, names, "Quest data");
}

Result<LevelRoster> LevelRoster::from_names(const dist::StockIndex& pc, const std::set<std::string>& names, const std::string& subject) {
    const u64 pc_list = hash_of(load_list_type(platform::Platform::Win10));
    if (names.empty()) {
        return std::vector{finding(Severity::Blocking, "QUEST.ROSTER.NO_EXTRACT",
                                   "The Quest extract has no named level load lists, so no level can be matched to a Quest twin.",
                                   subject)};
    }

    // A Quest level by the hash of its PC name; the lowspec variant wins over a plain one of the same name.
    std::unordered_map<u64, std::string> quest_level_of;
    for (const std::string& name : names) {
        const bool        lowspec = name.ends_with(kLowspec);
        const std::string base = lowspec ? name.substr(0, name.size() - kLowspec.size()) : name;
        auto [it, inserted] = quest_level_of.emplace(hash_of(base), name);
        if (!inserted && lowspec) it->second = name;
    }

    LevelRoster          roster;
    std::vector<Diagnostic> findings;
    for (const std::string& name : names) {
        if (!name.ends_with(kLowspec)) continue;
        const std::string pc_level = name.substr(0, name.size() - kLowspec.size());
        const u64         pc_hash = hash_of(pc_level);
        if (!pc.contains(pc_list, pc_hash)) continue;
        const std::optional<u64> parent = pc.stock_parent(pc_hash);
        if (!parent) {
            findings.push_back(finding(Severity::Warning, "QUEST.ROSTER.NOT_IN_ROSTER",
                                       "The PC level is not in the editor's level roster, so its Quest twin " + name + " is not used.", pc_level));
            continue;
        }
        std::string quest_parent;
        if (*parent != 0) {
            const auto it = quest_level_of.find(*parent);
            if (it == quest_level_of.end()) {
                findings.push_back(finding(Severity::Warning, "QUEST.ROSTER.NO_PARENT",
                                           "Quest ships " + name + " but not its parent level, so the twin is not used.", pc_level));
                continue;
            }
            quest_parent = it->second;
        }
        roster.twins_.push_back({pc_level, name, std::move(quest_parent)});
    }
    std::sort(roster.twins_.begin(), roster.twins_.end(), [](const LevelTwin& a, const LevelTwin& b) { return a.pc_level < b.pc_level; });

    Result<LevelRoster> result(std::move(roster));
    for (const Diagnostic& d : findings) result.add(d);
    return result;
}

std::optional<LevelTwin> LevelRoster::twin(std::string_view pc_level) const {
    const auto it = std::lower_bound(twins_.begin(), twins_.end(), pc_level,
                                     [](const LevelTwin& t, std::string_view name) { return t.pc_level < name; });
    if (it == twins_.end() || it->pc_level != pc_level) return std::nullopt;
    return *it;
}

}  // namespace echo::quest

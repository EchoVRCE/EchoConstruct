#include <echo/quest/quest_source.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <optional>
#include <unordered_map>

#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/platform/platform.hpp>

namespace echo::quest {

namespace {

constexpr std::string_view kLowspec = "_lowspec";
constexpr std::size_t      kParentOffset = 0x10;   // CGameLevelResource: the gamespace the level nests in

u64 hash_of(std::string_view name) { return static_cast<u64>(rad_hash(name)); }

u64 type_hash(std::string_view type, platform::Platform p) { return hash_of(std::string(type) + std::string(platform::platform_suffix(p))); }

std::string hex_name(u64 v) {
    char buf[19];
    std::snprintf(buf, sizeof buf, "0x%016llX", static_cast<unsigned long long>(v));
    return buf;
}

std::string_view base_of(std::string_view name) { return name.ends_with(kLowspec) ? name.substr(0, name.size() - kLowspec.size()) : name; }

}  // namespace

NameOf roster_level_names() {
    auto names = std::make_shared<std::unordered_map<u64, std::string>>();
    std::ifstream in(dist::registry_dir() / "level_roster.tsv");
    std::string   line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        const std::size_t a = line.find('\t');
        if (a == std::string::npos) continue;
        const std::size_t b = line.find('\t', a + 1);
        const std::string name = line.substr(a + 1, b == std::string::npos ? std::string::npos : b - a - 1);
        if (name.empty()) continue;
        names->emplace(hash_of(name), name);
        names->emplace(hash_of(name + std::string(kLowspec)), name + std::string(kLowspec));
    }
    return [names](u64 hash) {
        const auto it = names->find(hash);
        return it == names->end() ? std::string() : it->second;
    };
}

std::optional<u64> quest_level_parent(const QuestSource& source, u64 level_hash) {
    const Result<std::vector<u8>> row = source.read(AndroidKey{type_hash("cgamelevelresource", platform::Platform::Android), level_hash});
    if (!row.ok() || row.value().size() < kParentOffset + sizeof(u64)) return std::nullopt;
    u64 parent{};
    std::memcpy(&parent, row.value().data() + kParentOffset, sizeof parent);
    return parent;
}

Result<std::vector<QuestLevelEntry>> enumerate_quest_levels(const QuestSource& source, const dist::StockIndex& pc, const NameOf& name_of,
                                                            const ModeOf& mode_of) {
    const u64 quest_list = type_hash("carchiveresource", platform::Platform::Android);
    const u64 pc_list = type_hash("carchiveresource", platform::Platform::Win10);
    const u64 level_resource = type_hash("cgamelevelresource", platform::Platform::Android);

    std::vector<QuestLevelEntry>         entries;
    std::unordered_map<u64, std::string> base_by_quest_hash;
    for (const AndroidKey& key : source.keys()) {
        // Every archive has a load list; a level is the archive that also has a level resource.
        if (key.type != quest_list || !source.has(AndroidKey{level_resource, key.name})) continue;
        QuestLevelEntry e{.quest_name = name_of(key.name), .hash = key.name};
        if (!e.quest_name.empty()) base_by_quest_hash.emplace(key.name, std::string(base_of(e.quest_name)));
        entries.push_back(std::move(e));
    }
    if (entries.empty()) {
        return Result<std::vector<QuestLevelEntry>>(std::vector<Diagnostic>{
            {Severity::Blocking, "QI.CAT.NO_LEVELS", "the Quest data holds no level load lists", path_utf8(source.info().path), {}}});
    }

    // As on PC, every named level opens, globals included: only a level with no name stays closed.
    for (QuestLevelEntry& e : entries) {
        if (e.quest_name.empty()) {
            e.quest_name = hex_name(e.hash);
            e.unavailable_reason = "UNNAMED: no name is known for this level";
            continue;
        }
        const std::string base(base_of(e.quest_name));
        const std::optional<u64> pc_parent = pc.contains(pc_list, hash_of(base)) ? pc.stock_parent(hash_of(base)) : std::nullopt;
        if (pc_parent) {
            e.pc_twin = base;
            if (*pc_parent != 0) e.pc_parent = dist::stock_level_name(*pc_parent).value_or(hex_name(*pc_parent));
            if (mode_of) e.mode_family = mode_of(e.pc_twin, e.pc_parent);
        } else {
            // A map with no PC twin nests where its own level resource says, when PC knows that gamespace;
            // otherwise where every PC custom map nests.
            e.pc_parent = std::string(kfclvl::kParentLevelName);
            if (const std::optional<u64> quest_parent = quest_level_parent(source, e.hash)) {
                const auto it = base_by_quest_hash.find(*quest_parent);
                if (it != base_by_quest_hash.end() && pc.stock_parent(hash_of(it->second))) e.pc_parent = it->second;
            }
        }
    }
    std::sort(entries.begin(), entries.end(), [](const QuestLevelEntry& a, const QuestLevelEntry& b) { return a.quest_name < b.quest_name; });
    return Result<std::vector<QuestLevelEntry>>(std::move(entries));
}

}  // namespace echo::quest

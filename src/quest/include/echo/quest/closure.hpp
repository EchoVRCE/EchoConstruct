#pragma once
// QUEST-Q5: the asset carry closure. Everything an exported Quest map needs, each asset decided through its
// §3.2 family rule: on Quest (reference), carried as is (a), converted (b) or dropped (c). There is no refuse
// outcome; the only refusal is the QUEST.EMIT.NO_RULE hard stop, an internal table miss.
//
// Assets are keyed by their Win10 (type, name) on both platforms: stock names do not carry a platform suffix,
// and a Quest type maps back through platform::type_swaps().
#include <array>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>
#include <echo/platform/platform.hpp>
#include <echo/quest/report.hpp>
#include <echo/quest/rules.hpp>

namespace echo::quest {

class RowSource;

using AssetKey = std::pair<u64, u64>;   // (Win10 type, name)

struct AssetKeyHash {
    std::size_t operator()(const AssetKey& k) const noexcept {
        return static_cast<std::size_t>(k.first * 0x9E3779B97F4A7C15ull ^ k.second);
    }
};

// Each switch is one rule of the closure; the tests turn them off one at a time.
struct CarryRules {
    bool material_refs = true;      // the walk follows a model's or mesh list's material references
    bool retarget_shaders = true;   // a PC-only shaderset retargets its materials to a Quest row (F6 (b))
    // F13 (b): the Quest bank that holds every event of a PC-only bank (QS1); none means no candidate.
    std::function<std::optional<u64>(const AssetKey& bank)> nearest_bank;
    // F13 (b): the Win10 row names of the project's own banks, carried as QS.AUDIO.PROJECT_SOUND, never silent.
    std::vector<u64> project_banks;
};

// The referenced-asset files of one stock extract: instanced models, mesh lists, materials, textures and
// shadersets. A reference is a name of one of those types stored as a 64-bit value anywhere in a file.
// Nothing under the extract is ever written. Thread-safe: the per-file reference memo is guarded.
class AssetGraph {
public:
    // `extract_root` holds the manifest folders (16 hex digits each), or is one manifest folder itself.
    static Result<std::unique_ptr<AssetGraph>> load(const std::filesystem::path& extract_root, platform::Platform);
    // The same graph over a RowSource (its platform's types); rows are read on demand and the graph keeps the
    // source alive. path() is null for every key of such a graph: read through read() and read_sidecar().
    static Result<std::unique_ptr<AssetGraph>> load(std::shared_ptr<const RowSource> rows);

    static bool walks(u64 win10_type) noexcept;
    bool        contains(const AssetKey&) const noexcept;
    const std::filesystem::path* path(const AssetKey&) const noexcept;
    // A walked asset's bytes, or those of its GPU sidecar row (`sidecar_type` in the graph's platform).
    std::optional<std::vector<u8>> read(const AssetKey&) const;
    std::optional<std::vector<u8>> read_sidecar(const AssetKey&, u64 sidecar_type) const;
    std::size_t file_count() const noexcept { return files_.size(); }
    // Every walked key of `type`, sorted by name.
    std::vector<u64> names_of(u64 win10_type) const;

    // `root` and every walked asset it reaches, sorted. A root with no file yields itself alone.
    std::vector<AssetKey> closure(const AssetKey& root, const CarryRules& = {}) const;

private:
    AssetGraph() = default;
    const std::vector<AssetKey>& references(const AssetKey&) const;

    std::unordered_map<AssetKey, std::filesystem::path, AssetKeyHash> files_;   // empty paths for a RowSource graph
    std::shared_ptr<const RowSource>                                  rows_;
    std::unordered_map<u64, u64>                                      row_type_;   // Win10 type -> rows_ type
    std::unordered_map<u64, std::vector<u64>>                         types_of_name_;
    mutable std::mutex                                                memo_mutex_;
    mutable std::unordered_map<AssetKey, std::vector<AssetKey>, AssetKeyHash> memo_;
};

// A dependency archive of the exported level, flattened from its chain. `on_quest` when the Quest stock
// ships the level (as itself or its _lowspec twin): the Quest chain then loads its assets.
struct ParentArchive {
    u64                   level{};
    bool                  on_quest{};
    std::vector<AssetKey> entries;
};

// The exported list's entries plus every PC-only parent's entries, sorted and unique.
std::vector<AssetKey> needed_assets(std::span<const AssetKey> exported, std::span<const ParentArchive> chain);

enum class CarryOutcome : u8 { Reference, Same, Converted, Dropped };
std::string_view carry_outcome_name(CarryOutcome) noexcept;

struct CarryItem {
    AssetKey         key;
    Family           family{};
    CarryOutcome     outcome{};
    std::string_view rule;   // empty for a reference
    bool             quest_ships{};   // project content the Quest stock also ships: converted from the PC row all the same
};

// The project's own content (follow-up F1): models, mesh lists and meshes (F5), materials (F6 minus shaders) and
// textures (F7). A Quest export converts these from the project's PC rows even when the Quest stock ships the key;
// only shaders, which are platform code, and unwalked types stay Reference.
bool is_project_content(Family, u64 win10_type) noexcept;

struct CarryPlan {
    std::vector<CarryItem>  items;   // sorted by key, one per needed asset
    std::array<u32, 4>      counts{};   // by CarryOutcome
    const CarryItem*        find(const AssetKey&) const noexcept;
};

// Whether the Quest stock ships (Android type, name); production passes StockIndex::contains.
using QuestPresence = std::function<bool(u64 android_type, u64 name)>;

// `needed` plus the closure of every PC-only walked asset in it, each decided. Computed once per export.
Result<CarryPlan> plan_carry(const AssetGraph& pc, const QuestPresence& on_quest, std::span<const AssetKey> needed,
                             const CarryRules& = {});

// One entry per non-reference item. Same entries are marked unverified: a PC-only asset has no Quest twin.
Status report_carry(const CarryPlan&, ConversionReport&);

}  // namespace echo::quest

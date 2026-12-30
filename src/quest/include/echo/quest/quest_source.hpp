#pragma once
// A Quest corpus opened for import: an extract folder, an android package set, or an archive holding one
// (QUEST_IMPORT_DESIGN §4.4, §5, §9.4). Read-only and bounded by SourceLimits.
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/quest/byte_source.hpp>
#include <echo/quest/keys.hpp>

namespace echo::dist {
class StockIndex;
}

namespace echo::quest {

struct CombatLayer;

enum class QuestSourceKind : u8 { Extract, Packages, Archive };

struct QuestSourceInfo {
    QuestSourceKind          kind{QuestSourceKind::Extract};
    std::filesystem::path    path;
    std::vector<std::string> manifests;   // hex names, sorted
    std::size_t              rows{};
};

class QuestSource {
public:
    // Refuses QUEST.SRC.{NOT_FOUND, NO_ANDROID_DATA, AMBIGUOUS, DAMAGED, LIMIT, UNSAFE_ENTRY}. Never writes beside `path`.
    // An archive's deflated entries are inflated into a temp folder under `cache_dir` (empty = the app cache),
    // removed when the source closes or the open fails.
    static Result<QuestSource> open(const std::filesystem::path&, const SourceLimits& = {}, const std::filesystem::path& cache_dir = {});
    const QuestSourceInfo&     info() const noexcept;
    bool                       has(AndroidKey) const noexcept;   // O(1)
    Result<std::vector<u8>>    read(AndroidKey) const;           // decompresses only that row's frame
    std::optional<u32>         size(AndroidKey) const noexcept;  // of the row, as its manifest lists it
    std::span<const AndroidKey> keys() const noexcept;           // sorted
    u64                        frames_decompressed() const noexcept;

    struct State;

private:
    // export_context.hpp (Quest export P7): stock parts from the stock folder, the pack's parts from its own.
    friend Result<QuestSource> lay_combat_over(QuestSource, const CombatLayer&);
    friend Result<QuestSource> open_overlay_source(const std::filesystem::path&, std::span<const u8>, const std::filesystem::path&,
                                                   const SourceLimits&);
    friend Result<QuestSource> open_stock_under_pack(const std::filesystem::path&, u64, std::span<const u8>, const SourceLimits&);
    explicit QuestSource(std::shared_ptr<State> state) : state_(std::move(state)) {}
    Result<std::vector<u8>> read_row(u32 manifest_index, u32 row_index) const;
    std::shared_ptr<State> state_;
};

struct QuestLevelEntry {
    std::string quest_name;
    u64         hash{};
    std::string pc_twin, pc_parent;      // "" = none / root
    std::string mode_family;             // from ModeOf(pc_twin, pc_parent); "" = infer
    std::string unavailable_reason;      // "" = openable
};

using NameOf = std::function<std::string(u64)>;
// The family name of the stock level's mode ("arena", "social", ...), the string model::stored_mode_of reads;
// "" when the pair is not a stock family. The caller supplies it because the mode lives above this module.
using ModeOf = std::function<std::string(std::string_view pc_twin, std::string_view pc_parent)>;

Result<std::vector<QuestLevelEntry>> enumerate_quest_levels(const QuestSource&, const dist::StockIndex& pc, const NameOf&,
                                                            const ModeOf&);

// Names for the levels of the editor's stock roster (registry level_roster.tsv): X and X_lowspec, by hash.
NameOf roster_level_names();
// The gamespace hash a Quest level's CGameLevelResource names (+0x10); nothing when the level has no such row.
std::optional<u64> quest_level_parent(const QuestSource&, u64 level_hash);

}  // namespace echo::quest

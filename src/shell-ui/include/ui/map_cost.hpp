#pragma once
// W2-COST: how heavy the open map is on PC and on Quest, each against the heaviest stock level of that
// platform. Measured in a background job when the document settles, never per frame; the chip, the Map cost
// window and the map_cost agent read take the latest snapshot.
#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <echo/foundation/id_name.hpp>
#include <echo/document-model/document.hpp>
#include <echo/importers/resource_closure.hpp>
#include <echo/quest/budget.hpp>
#include <echo/quest/closure.hpp>
#include <echo/quest/emit_quest.hpp>
#include <echo/quest/quest_preflight.hpp>
#include <echo/quest/static_merge.hpp>
#include <ui/custom_sounds.hpp>

namespace echo::quest {
class QuestContextCache;
}

namespace echo::ui {

struct CostColumn {
    bool        measured{};
    std::string missing;   // why the column has no numbers: no game files, no Quest data, still loading
    u64         triangles{}, texture_bytes{};
    u64         ref_triangles{}, ref_texture_bytes{};
    std::string ref_triangle_level, ref_texture_level;
    u64         memory_bytes{}, ref_memory_bytes{};   // Quest: the whole map as the export will write it, and its limit
    // The share of the memory limit where there is one, else the larger share of the two references, in percent; 0 when not
    // measured. The Quest export has no limit on a whole map's triangles.
    u32 percent() const noexcept;
};

struct CostContributor {
    u64         nodeid{};
    std::string name;
    u64         triangles{};
    u32         draws{};
};

struct ActorTriangles {
    ActorId actor{};
    u64     triangles{};
};

enum class CostBasis : u8 { None, Live };

struct MapCost {
    u64       revision{};
    CostBasis basis = CostBasis::None;
    std::string measured_at;   // "14:05", local time
    u32 objects{}, lights{}, runtime_lights{}, scripts{};
    u64 draw_calls{};          // one per drawn submesh of every placed object
    u32 undecoded{};           // walked files whose header did not decode; they count zero
    CostColumn pc, quest;
    std::vector<CostContributor> top;   // the heaviest placed objects by triangles, at most kCostTopCount
    std::vector<ActorTriangles>  object_triangles;   // every still object: what the Quest export combines and simplifies
    std::vector<quest::CostItem> quest_textures;   // the heaviest textures by the Quest estimate, in bytes, largest first
    std::vector<quest::QuestPreflightLine> quest_preflight;   // the Quest "Before export" lines
    quest::QuestLoadEstimate               quest_load;        // the map in the Quest budget columns (§3.8)
};
inline constexpr std::size_t kCostTopCount = 10;

// Whether the map fits a headset: the one answer Check map, Export, the bottom row and the assistant give.
struct QuestFit {
    enum class Verdict : u8 { Measuring, Fits, LosesDetail, TooHeavy };
    Verdict     verdict = Verdict::Measuring;
    u32         percent{};   // of what the export can still bring down to the limits
    std::string text;        // "fits.", as the end of "Quest: ..."; empty while measuring
    bool operator==(const QuestFit&) const = default;
};
// What the export brings the busiest spot down to, and the most it can. Measured on the game's own Arena with every object
// drawn: of 844,068 triangles 114,700 are left at the simplest, 200,000 in a normal export.
inline const u64     kQuestSpotTriangles = quest::MergeOptions{}.cell_triangle_target;
inline constexpr u64 kQuestExportLeaves = 7;   // one triangle in so many
inline const u64     kQuestSpotMost = kQuestExportLeaves * kQuestSpotTriangles;
// `spot`: the still objects' triangles in the busiest spot, before the export (ui/busiest_spot.hpp); nullopt while measured.
QuestFit quest_fit(const CostColumn& quest, std::optional<u64> spot);

// "Live: measured at 14:05 from the map as it is now", or "" with no measurement. The chip and the window
// always show it, so a number never appears without its basis.
std::string cost_basis_text(const MapCost&);

struct ModelCost {
    u64 triangles{};
    u32 draws{};
};

// A PC load as the Quest budget measures one: the closure of the entries in the PC graph, textures from their
// headers as stored (PC bytes), triangles of each model's near tier and each mesh list's draws.
struct PcLoad {
    u64 triangles{}, texture_bytes{};
    u32 undecoded{};
    std::unordered_map<u64, ModelCost> models;   // by model or mesh list name
};
PcLoad measure_pc_load(const quest::AssetGraph& pc, std::span<const quest::AssetKey> entries);

struct PcReference {
    u64         key{};
    u64         triangles{}, texture_bytes{};
    std::string triangle_level, texture_level;
};
// Identity of what the reference is measured from: every stock list's level and entries and the file count.
u64 pc_reference_key(std::span<const importers::StockList>, std::size_t file_count);
// The maximum over every named PC stock level's own load list. `cancel` stops it between levels (nullopt).
std::optional<PcReference> pc_reference(const quest::AssetGraph& pc, const importers::CorpusResources&,
                                        const std::atomic<bool>* cancel = nullptr);
std::optional<PcReference> read_pc_reference(const std::filesystem::path& file, u64 key);
void                       write_pc_reference(const std::filesystem::path& file, const PcReference&);

// The map's stock load-list entries as export derives them, without writing anything: the level's own stock
// list plus the closure of every stock root the Document names that the list does not load (the calls
// extend_load_list makes). Document-held meshes and textures are measured from the Document instead.
std::vector<quest::AssetKey> map_stock_entries(const importers::CorpusResources&, const model::Document&,
                                               std::string_view level, std::string_view parent,
                                               std::span<const u64> opened_values);

enum class CostMutant : u8 { None, QuestRawBytes, HideBasis, SettingsNotFolded, StockProbes };
// "quest-raw-bytes", "hide-basis", "settings-not-folded", "stock-probes"; anything else None
CostMutant parse_cost_mutant(std::string_view);
void       set_cost_mutant(CostMutant);

struct CostInputs {
    const model::Document*            doc{};
    u64                               revision{};
    std::span<const quest::AssetKey>  stock_entries;
    const quest::AssetGraph*          pc_graph{};      // null: no PC game files
    const PcReference*                pc_reference{};  // null: not measured yet
    const quest::QuestBudget*         quest_budget{};  // null: no Quest data (yet)
    std::span<const quest::LevelDemand> quest_levels;  // the map's own stock level, as the export measures it, then its copied levels
    std::size_t                       level_entries{}; // the first of stock_entries that quest_levels.front() holds
    std::string                       pc_missing, quest_missing;
};
// What the Quest export plans from: the stock entries measured at the ASTC 4x4 estimate plus the Document's
// own meshes and textures. The Quest column is plan_budget's "before" totals of this input.
quest::BudgetInput quest_budget_input(const CostInputs&);
// The whole map's memory after the export's fit, with the project's Quest settings.
quest::BudgetPlan  quest_memory_plan(const CostInputs&);
MapCost            measure_map_cost(const CostInputs&);

// The background half: one job in flight, started 2 s after the document last changed; a newer revision
// waits for the running job and then measures again. Caches the PC graph, the corpus index, the PC reference
// (also on disk) and the Quest export context across measurements.
struct CostRequest {
    std::shared_ptr<const model::Document> doc;
    u64                                    revision{};
    std::string                            level, parent;
    std::vector<std::string>               copied_levels;   // the stock levels whose copies ship with the map
    std::filesystem::path                  pc_corpus, quest_data;
    foundation::IdNamerSources             names;   // the launch's document snapshot and game names (rule W)
    bool                                   quest_target{};    // session.export_targets().quest
    persist::QuestRuntime                  quest_runtime{};   // session.quest_export().runtime
    std::vector<quest::PreflightSound>     sounds;            // session.custom_sounds() (<= 64); the job fills pcm_bytes
    std::filesystem::path                  sounds_dir;        // the project dir, for WAV headers
    std::vector<quest::PcOnlyLine>         pc_only;           // pc_only_things of the session, in words
};

// The Document's component types for the Quest "Before export" lines: per Win10 type its count and first 8 owning
// actors, sorted by type.
std::vector<quest::TypeUse> quest_type_uses(const model::Document&);

// The Document's own reflection-probe set as the Quest export weighs it: one cube a probe at the ASTC 4x4 rate,
// which is BC6H's (codecs::kProbeCubeBytes). Nothing when the level ships its stock set; the job then counts the
// stock entries' sets. The export writes the level's one set, so an own set replaces the stock one.
std::optional<u64> own_probe_set_quest_bytes(const model::Document&);

// The request's sounds: each one's name and ids, the project bank id last; pcm_bytes stays 0 (the job reads it).
std::vector<quest::PreflightSound> preflight_sounds(const CustomSoundSet&);

// Session state outside the Document that changes the Quest lines.
struct CostSettings {
    bool                  quest_target{};
    persist::QuestRuntime runtime{};
    const CustomSoundSet* sounds{};
    std::string_view      quest_data;
    u64                   graph_revision{};   // the graph store's revision
    std::string_view      mode_answer;        // the game mode's name with its target
    u32                   lights{}, runtime_lights{};   // the edit revision leaves lights out: moving one changes no cost
};
u64 cost_settings_fingerprint(const CostSettings&) noexcept;

// The meter's revision: edit + scene + a counter bumped whenever the settings fingerprint changes, so changing only
// the runtime, the targets, the sounds or the Quest data measures again. Each term only grows, so the sum does too.
class CostRevision {
public:
    u64 operator()(u64 edit_revision, u64 scene_revision, const CostSettings&) noexcept;

private:
    std::optional<u64> fingerprint_;
    u64                changes_{};
};

class MapCostMeter {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr Clock::duration kSettle = std::chrono::seconds(2);

    MapCostMeter();
    ~MapCostMeter();   // cancels and waits for the running job
    MapCostMeter(const MapCostMeter&) = delete;
    MapCostMeter& operator=(const MapCostMeter&) = delete;

    // Per frame: compares the revision with the last one seen and the clock with the settle deadline; calls
    // `make` (which copies the document) only when a measurement is due: every frame, until it returns a request.
    template <class MakeRequest>
    void tick(u64 revision, Clock::time_point now, MakeRequest&& make) {
        if (revision != seen_revision_) {
            seen_revision_ = revision;
            changed_at_ = now;
            due_ = true;
        }
        if (due_ && (forced_ || now - changed_at_ >= kSettle) && !busy_.load(std::memory_order_acquire)) {
            if (std::optional<CostRequest> request = make()) {
                due_ = forced_ = false;
                start(std::move(*request));
            }
        } else if (!due_ && quest_waiting_.load(std::memory_order_acquire) && quest_ready() && !busy_.load(std::memory_order_acquire)) {
            due_ = forced_ = true;   // the Quest data finished loading: measure again with it
        }
    }
    void refresh() noexcept { due_ = forced_ = true; }   // the next tick measures without waiting for the settle
    bool busy() const noexcept { return busy_.load(std::memory_order_acquire); }
    std::shared_ptr<const MapCost> snapshot() const;
    void clear();   // no level open
    void stop() noexcept { cancel_ = quest_progress_.cancel = true; }   // for the close: the running job returns early

private:
    struct Caches;
    void start(CostRequest);
    void run(CostRequest);
    bool quest_ready() const noexcept;

    u64                            seen_revision_ = ~0ull;
    Clock::time_point              changed_at_{};
    bool                           due_{}, forced_{};
    std::atomic<bool>              busy_{false}, cancel_{false}, quest_waiting_{false};
    quest::QuestEmitProgress       quest_progress_;   // only its cancel is used
    std::atomic<u64>               generation_{0};   // clear() bumps it; a job publishes only into its own
    mutable std::mutex             mutex_;
    std::shared_ptr<const MapCost> snapshot_;
    std::unique_ptr<Caches>        caches_;
    std::future<void>              worker_;   // last: its destructor waits for the job
};

// The editor's one meter, shared by the status chip, the Map cost window and the map_cost agent read.
MapCostMeter& map_cost_meter();
// The still objects' triangles in the busiest spot, before the Quest export; nullopt until measured.
std::optional<u64> busiest_quest_spot();
void               set_busiest_quest_spot(std::optional<u64> triangles);
QuestFit           quest_fit_now();
std::filesystem::path map_cost_cache_dir();   // beside the Quest export context cache

}  // namespace echo::ui

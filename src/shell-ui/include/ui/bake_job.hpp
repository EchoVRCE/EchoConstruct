#pragma once

// Running a bake from the editor (BAKE design 4.6, frozen at BK-S; BK9b implements the cache, the
// job and the controller). Everything 4.6 declares is unchanged; BK9b only adds declarations
// (BakePipeline, the limits, the overloads that take them, and the controller's snapshot filler).

#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <thread>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/bakes/bake_types.hpp>
#include <echo/bakes/lightmap_merge.hpp>
#include <echo/bakes/volume_gate.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/renderer/bake.hpp>
#include <ui/controller.hpp>
#include <ui/map_builder.hpp>

namespace echo::render { class PreviewRenderer; }
namespace echo::gpusafe { class HeavyGpuJob; }

namespace echo::ui {

class EditorSession;

// Progress stages (BakeProgress::stage indexes this; the 5.1 strings).
// kStageQuestTextures runs first, though numbered last: the stages before it keep their numbers.
enum BakeStage : u32 { kStageGather = 0, kStageCharts, kStageLighting, kStageEncoding, kStageReflections, kStageQuestTextures, kStageDone };
inline constexpr const char* kBakeStageNames[] = {"Gathering scene", "Placing new charts", "Lighting", "Encoding",
                                                  "Reflections", "Compressing Quest textures", "Done"};

enum class BakeReason : u8 { Manual, Play, Export };
// How long each stage may go without progress before StageWatch cancels the bake; zero turns the watch off for it.
// kStageQuestTextures is left zero: the CPU encode it waits on never stalls the GPU.
inline constexpr std::chrono::milliseconds kStageWatchDefault{60000};
struct StageWatchLimits {
    std::array<std::chrono::milliseconds, kStageDone> per_stage{kStageWatchDefault, kStageWatchDefault, kStageWatchDefault,
                                                                kStageWatchDefault, kStageWatchDefault};
};
// A selective rebake: Full lights every surface; the other modes merge into the bound bake's cached lightmaps
// and never light a static the document pins ("Keep original bake").
struct RebakeScope {
    bakes::RebakeMode mode{bakes::RebakeMode::Full};
    std::vector<u64> selected;                       // Selected: nodeids
    std::vector<bakes::InstanceBakeState> states;    // OutOfDate: each static's state when the bake was asked for
};
struct BakeRequest {
    bakes::BakeQuality quality{bakes::BakeQuality::Preview};
    BakeReason         reason{BakeReason::Manual};
    StageWatchLimits   watchdog{};
    RebakeScope        scope{};
};

struct BakeCacheLimits {
    u64 memory_bytes{512ull << 20};              // artifacts the cache itself keeps loaded
    u64 disk_bytes{8ull << 30};                  // every entry on disk together
    u32 newest_per_quality{3};                   // per part
};

class BakeCache {                                // internally locked; any thread
public:
    explicit BakeCache(std::filesystem::path root);          // <project>.bake/
    BakeCache(std::filesystem::path root, BakeCacheLimits);
    ~BakeCache();
    std::shared_ptr<const bakes::LightingArtifacts> find_lighting(const model::Sha256& key) const;
    std::shared_ptr<const bakes::ProbeArtifacts>    find_probes(const model::Sha256& key) const;
    Status store(const bakes::LightingArtifacts&);           // L-<hex>.tmp/ -> rename; keeps newest 3 per quality
    Status store(const bakes::ProbeArtifacts&);              // P-<hex>.tmp/ -> rename; same policy
    // A lighting entry's raw lightmaps (lightmaps.bin in its folder, gone with it); the entry must be stored first.
    Status store_lightmaps(const bakes::LightmapBase&);
    std::shared_ptr<const bakes::LightmapBase> find_lightmaps(const model::Sha256& key) const;
    u64 disk_bytes() const;
    u64 memory_bytes() const;
    // Which bake was made from a map, by a digest of its LightingFingerprints; kept on disk beside the entries,
    // so a later open finds the bake of any map it edits back to. Parts no longer cached come back empty.
    void note_baked_from(u64 fingerprints_digest, const bakes::BakeState&);
    bakes::BakeState find_baked_from(u64 fingerprints_digest) const;
private:
    void load_baked_from();
    struct State;
    std::filesystem::path root_;
    std::unique_ptr<State> state_;
};
// `<project>.bake/` beside a saved project; an unsaved one uses the user's cache directory.
std::filesystem::path bake_cache_root(const EditorSession&);
std::filesystem::path user_bake_cache_dir();     // <app data>/bake-cache
// Names a map for the cache's baked-from index: equal fingerprints, equal digest.
u64 fingerprint_digest(const bakes::LightingFingerprints&);

// Worker thread: gathers the unedited level of `snapshot` as a bake would. Not cached.
BakeSupport bake_support(const ExportSnapshot&);

// A bind() whose lightmap build and texture upload run on a worker over copies of the level, so the
// UI thread only swaps the result in. Destroying it waits for the worker.
class PendingBind {
public:
    PendingBind(const EditorSession& viewport_session, render::PreviewRenderer& viewport, const bakes::BakeState& state);
    ~PendingBind();
    PendingBind(const PendingBind&) = delete;
    PendingBind& operator=(const PendingBind&) = delete;

    bool ready() const noexcept;
    // UI thread, once ready(): shows the bake, with bind()'s result.
    Status install();

private:
    struct Built;
    const EditorSession&     session_;
    render::PreviewRenderer& viewport_;
    std::shared_ptr<Built>   built_;
    std::thread              worker_;
};

// The pieces of a bake that differ between the editor and a test. The base class IS the editor's
// pipeline (corpus gather, the GPU bakers, the viewport binding); a test overrides the
// bakers with a fake. Every method but bind runs on a worker.
class BakePipeline {
public:
    BakePipeline() = default;
    // `viewport_session`: the open level bind() shows a bake over; without one bind refuses.
    explicit BakePipeline(const EditorSession* viewport_session) : viewport_session_(viewport_session) {}
    virtual ~BakePipeline() = default;
    virtual Result<bakes::BakeInputs> gather(const ExportSnapshot&, bakes::BakeQuality, const bakes::StockState&);
    virtual bakes::BakeKeys keys(const bakes::BakeInputs&);
    virtual Result<bakes::LightingArtifacts> bake_lighting(const bakes::BakeInputs&, render::BakeProgress&,
                                                           const std::atomic<bool>& cancel);
    // bake_lighting merged into `base`, whose raw lightmaps `rebake` carries: only the charts it names (and charts
    // the base has no texels for) are traced, and pages it leaves alone ship `base`'s bytes.
    virtual Result<bakes::LightingArtifacts> rebake_lighting(const bakes::BakeInputs&, const bakes::LightmapRebake& rebake,
                                                             const bakes::LightingArtifacts& base, render::BakeProgress&,
                                                             const std::atomic<bool>& cancel);
    // `lighting` is what the probes are captured over; null means the level's stock lighting.
    virtual Result<bakes::ProbeArtifacts> bake_probes(const ExportSnapshot&, const bakes::BakeInputs&,
                                                      const bakes::LightingArtifacts* lighting,
                                                      render::BakeProgress&, const std::atomic<bool>& cancel);
    // The unedited level's fingerprints, opened from the corpus.
    virtual Result<bakes::LightingFingerprints> stock_fingerprints(const ExportSnapshot&);
    // Worker thread: whether the level's own light map has no baked page (bakes::light_map_is_empty); false when
    // it cannot be read. What a level opened unedited still needs from its files for its stock set.
    virtual bool light_map_empty(const ExportSnapshot&);
    // UI thread. Rebuilds the viewport's lighting through build_bound_lightmaps over its current scene and
    // mesh scene; an empty state restores the level's own. A state that cannot be drawn leaves it as it was.
    virtual Status bind(render::PreviewRenderer&, const bakes::BakeState&);
    // UI thread: bind() with its build and upload started on a worker. Null: bind() it here instead
    // (no level open, or a pipeline that binds synchronously).
    virtual std::unique_ptr<PendingBind> begin_bind(render::PreviewRenderer&, const bakes::BakeState&);
    // bake_support, cached per level and game-files folder.
    virtual BakeSupport support(const ExportSnapshot&);

private:
    const EditorSession* viewport_session_{};
};
std::shared_ptr<BakePipeline> editor_bake_pipeline(const EditorSession* viewport_session = nullptr);

// `inner` with the machine-wide GPU lock (an exclusive heavy job) taken at the first call that works on the GPU
// (bake_lighting, rebake_lighting, bake_probes) and held until destroyed, so a ship whose bake is current never
// waits for the GPU and one that bakes holds a single lock scope. `give_up` turning true ends a wait: that GPU
// call then fails with no diagnostic. `on_wait` runs once when another process holds the lock.
class GpuLockedPipeline final : public BakePipeline {
public:
    GpuLockedPipeline(std::shared_ptr<BakePipeline> inner, const char* job_name, const std::atomic<bool>& give_up,
                      std::function<void()> on_wait);
    ~GpuLockedPipeline() override;
    GpuLockedPipeline(const GpuLockedPipeline&) = delete;
    GpuLockedPipeline& operator=(const GpuLockedPipeline&) = delete;

    bool asked_for_gpu() const noexcept { return asked_; }
    bool held() const noexcept;

    Result<bakes::BakeInputs> gather(const ExportSnapshot&, bakes::BakeQuality, const bakes::StockState&) override;
    bakes::BakeKeys keys(const bakes::BakeInputs&) override;
    Result<bakes::LightingArtifacts> bake_lighting(const bakes::BakeInputs&, render::BakeProgress&,
                                                   const std::atomic<bool>& cancel) override;
    Result<bakes::LightingArtifacts> rebake_lighting(const bakes::BakeInputs&, const bakes::LightmapRebake& rebake,
                                                     const bakes::LightingArtifacts& base, render::BakeProgress&,
                                                     const std::atomic<bool>& cancel) override;
    Result<bakes::ProbeArtifacts> bake_probes(const ExportSnapshot&, const bakes::BakeInputs&, const bakes::LightingArtifacts* lighting,
                                              render::BakeProgress&, const std::atomic<bool>& cancel) override;
    Result<bakes::LightingFingerprints> stock_fingerprints(const ExportSnapshot&) override;
    bool light_map_empty(const ExportSnapshot&) override;
    Status bind(render::PreviewRenderer&, const bakes::BakeState&) override;
    std::unique_ptr<PendingBind> begin_bind(render::PreviewRenderer&, const bakes::BakeState&) override;
    BakeSupport support(const ExportSnapshot&) override;

private:
    bool hold_gpu();

    std::shared_ptr<BakePipeline> inner_;
    const char*                   job_name_;
    const std::atomic<bool>&      give_up_;
    std::function<void()>         on_wait_;
    bool                          asked_ = false;
    std::unique_ptr<gpusafe::HeavyGpuJob> job_;
};

// The texel density and padding of an unedited stock level's own lightmap charts (measure_stock_charts).
// A map that keeps none of those charts cuts its new ones at its source level's density: a template
// records it, and the pipeline's gather measures the source for a map that recorded none.
Result<codecs::ChartDensity> measure_chart_density(const ExportSnapshot& stock);
// The snapshot's static layout and its reflection-probe set, without lighting (probe_fit.hpp).
Result<bakes::BakeInputs> gather_layout(const ExportSnapshot&);

// The parts a bake and an export of `doc` enable, first rule that applies:
//  1. a blank map (codecs::stock_world_removed) whose level cannot bake: BAKE.UNSUPPORTED, since it
//     has no lighting at all;
//  2. a blank map: `shipped` with lighting on. Its source level's lighting was baked for a world it
//     no longer has, so there is no stock lighting to carry: an export bakes it, and refuses it
//     stale. Its volumes bake when `shipped.volumes` is on (the stock ones light the removed world);
//  3. a level that cannot bake: no part (the export keeps the stock lighting, with a Warning);
//  4. otherwise `shipped` less the volumes: a stock-derived map keeps its stock volumes (D1), which
//     are exact away from the edits, until the volume bake passes VP's gates.
Result<bakes::BakeParts> bake_parts_for(const model::Document& doc, bakes::BakeParts shipped, const BakeSupport& support);
// "Bake my own reflections": the document holds its own probe set (Fit reflection probes to layout), so the bake
// captures those probes even on a level whose verdict keeps the original reflections. Removing the set turns it off.
bool bakes_own_reflections(const model::Document& doc);
// BAKE.PROBE.EMPTY's heal, for a bake that captures probes: a level with none takes the set "Fit reflection probes to
// layout" places, in inputs.probes and probe_parallax, with a Warning in `notes`. Null, with the inputs unchanged,
// when the level has probes or its layout fits none (the capture then refuses). The fit is deterministic, so the
// export's key check fits the same set the bake captured.
std::shared_ptr<const bakes::ProbeSet> fit_empty_probes(bakes::BakeInputs&, std::vector<Diagnostic>& notes);
// The shipped solver could not rebuild this level's light from its lamps (fits.tsv: BAKE.LIGHTING.UNUSABLE_STOCK) and
// the map has no solved light of its own. A bake then lights the new objects only: the level's own, moved ones too,
// keep the game's light map, and its reflections and volumes stay.
bool keeps_game_light(const std::string& level, const model::Document& doc);
bool keeps_game_light(const ExportSnapshot&);   // by the level its lighting comes from, not by the map's own name
// `parts` less what such a map keeps from the game; any other map's unchanged.
bakes::BakeParts without_kept_light(bakes::BakeParts parts, const std::string& level, const model::Document& doc);
// Whether `support` changes what bake_parts_for answers: a blank map, or any part shipped.
bool bake_support_matters(const model::Document& doc, bakes::BakeParts shipped);
// bake_parts_for over `snapshot`: its bake_support when set, else `pipeline`'s, read only when it matters. On a PC
// without DXR a map whose lighting is not stock gets a Warning BAKE.NO_DXR: it ships the level's original lighting.
Result<bakes::BakeParts> bake_parts_for(const ExportSnapshot& snapshot, bakes::BakeParts shipped, BakePipeline& pipeline);

// A Quest level's texture stand-ins are not the textures its map ships, so no bake samples them (QOPEN P3): waits
// under kStageQuestTextures, counting the snapshot's encoder, then refuses QUEST.TEXTURES.PENDING for stand-ins it left
// (cancelled or refused), and BAKE.CANCELLED on `cancel`. Returns at once when the snapshot lists none.
Status wait_for_quest_textures(const ExportSnapshot&, render::BakeProgress&, const std::atomic<bool>& cancel);

// Worker thread. Returns the state an export of `snapshot` ships. Only the parts `enabled` names are
// ever baked or required (V2-1); a disabled or stock part ships stock. For each enabled non-stock
// part it reuses a cached part whose key matches at >= min_quality, else bakes it at min_quality
// (probes after lighting). Probes are never captured over stale stock lighting.
Result<bakes::BakeState> ensure_bake(const ExportSnapshot& snapshot, bakes::BakeQuality min_quality,
                                     bakes::BakeParts enabled, BakeCache&, render::BakeProgress&,
                                     const std::atomic<bool>& cancel);
Result<bakes::BakeState> ensure_bake(const ExportSnapshot& snapshot, bakes::BakeQuality min_quality,
                                     bakes::BakeParts enabled, BakeCache&, render::BakeProgress&,
                                     const std::atomic<bool>& cancel, BakePipeline&, const RebakeScope& scope = {});

// The lighting a Play with "Bake before Play" off ships when its lighting is stale.
enum class PlayLighting {
    Current,        // current, or baked because may_bake
    LastBake,       // the bound bake, stale but its charts still place (chart_plan_places)
    Original,       // the level's own stock lighting: no bound bake places
    BlankMapBaked,  // a blank map has no lighting of its own to fall back on, so it baked anyway
    Simple,         // no bake could run on a blank map: flat sky lighting (fallback_lighting_for_ship)
};

// ensure_bake, and what then ships. With `may_bake` false (Play with "Bake before Play" off) a part
// with a current bake, bound or cached, still ships it. Stale lighting ships the bound bake while its
// charts still place, else the level's original lighting; the probes over it ship stock. A blank map
// (codecs::stock_world_removed) has no original lighting, so it bakes anyway, calling
// `before_blank_map_bake` first.
struct ShippedBake {
    bakes::BakeState state;
    bakes::BakeParts parts;                      // `enabled` less the parts left stock
    PlayLighting     lighting{PlayLighting::Current};
    u32              edits_since{};              // LastBake: the edits since that bake
    u32              added_since{};              // LastBake: props added since that bake; they claim no chart and ship unlit
    bool             original_reflections{};     // current lighting, stale reflections left stock
    std::optional<u32> relit;                    // merged into the bound bake: the statics lit again (0: it shipped as is)
};
// What Play and Export ship when no bake can run: no ray-tracing GPU, a driver failure, or a bake that failed. A
// stock-derived map keeps a current or last bake while its charts still place, else the level's original lighting
// (bake_for_ship with may_bake off). A blank map has neither, so it gets flat_sky_lighting, never cached and keyed
// apart from a real bake so it always reads out of date. With no bake folder the stock-derived map ships original.
Result<ShippedBake> fallback_lighting_for_ship(const ExportSnapshot&, bakes::BakeParts enabled, BakeCache*, BakePipeline&,
                                               const std::atomic<bool>& cancel);
// Every charted texel lit by the map's sky alone, the same on every normal, with no shadow on its sun or lights:
// encoded on the CPU. A sky too dark to see by is raised to a dim grey, so the level never ships black.
Result<bakes::LightingArtifacts> flat_sky_lighting(const bakes::BakeInputs&);
// Whether Play and Export ship fallback lighting after this bake refusal instead of stopping. A cancel, the level
// still opening (BAKE.NO_STOCK), a GPU reset (the editor restarts its device and offers the bake again) and the
// Quest texture wait keep their refusal.
bool bake_refusal_has_fallback(std::span<const Diagnostic>);
// The plain cause a fallback names: "this PC has no ray-tracing GPU", else the refusal's own sentence.
std::string fallback_cause(std::span<const Diagnostic>);
// BAKE.FALLBACK's Warning: what ships instead, why, and that Bake again lights it fully.
std::string fallback_lighting_text(const ShippedBake&, std::string_view cause);
inline constexpr const char* kFallbackCode = "BAKE.FALLBACK";
inline constexpr std::string_view kNoRayTracingCause = "this PC has no ray-tracing GPU";

// The scope Export and Play bake in: only the statics out of date against the bound bake (pins kept), or every
// surface when `full` ("Full re-bake on export") or when no bake is bound to merge into.
RebakeScope ship_scope(const ExportSnapshot&, bool full);
// The toolbar note for a LastBake Play: "Playing with last bake (N edits since)", and when props were
// added since, "…; new objects unlit until you bake)".
std::string last_bake_note(const ShippedBake&);

Result<ShippedBake> bake_for_ship(const ExportSnapshot& snapshot, bakes::BakeQuality min_quality, bool may_bake,
                                  bakes::BakeParts enabled, BakeCache&, render::BakeProgress&,
                                  const std::atomic<bool>& cancel, BakePipeline&,
                                  const std::function<void()>& before_blank_map_bake = {}, const RebakeScope& scope = {});

// What an export of `snapshot` ships and must check (4.7): `state` from ensure_bake with the parts not
// in `enabled` dropped, the level's stock state, the keys of the current inputs at each shipped
// part's quality, and require_fresh_* = `enabled` (V2-1: a disabled part never refuses). Gathers only
// when an enabled part is not stock.
Result<BakeStageInput> bake_stage_input(const ExportSnapshot& snapshot, const bakes::BakeState& state,
                                        bakes::BakeParts enabled, BakePipeline&);
// The same for what bake_for_ship shipped: a LastBake part ships without being required fresh.
Result<BakeStageInput> bake_stage_input(const ExportSnapshot& snapshot, const ShippedBake& shipped, BakePipeline&);

// Watches a running bake from its own thread. It cancels the bake when nothing moves (the stage and its progress, the
// GPU phase and step, the preview fence, pipeline compiles, submissions) for the stage's limit, or at once after a
// device removal anywhere in the process. A thread stuck inside the driver cannot be freed; the cancel stops every
// later submission, and the bake log names the step that stalled.
class StageWatch {
public:
    StageWatch(const render::BakeProgress&, std::atomic<bool>& cancel, StageWatchLimits,
               std::function<void(const Diagnostic&)> on_stop = {});
    ~StageWatch();
    StageWatch(const StageWatch&) = delete;
    StageWatch& operator=(const StageWatch&) = delete;
    // What the user is told once the watch cancelled the bake.
    std::optional<Diagnostic> stopped() const;
    struct State;

private:
    std::unique_ptr<State> state_;
};

class BakeJob {                                  // PlayJob's pattern: one worker; poll()/cancel() from the UI thread
public:
    BakeJob(ExportSnapshot, BakeRequest, std::shared_ptr<BakeCache>);
    BakeJob(ExportSnapshot, BakeRequest, std::shared_ptr<BakeCache>, std::shared_ptr<BakePipeline>, bakes::BakeParts);
    ~BakeJob();                                  // cancels and joins
    struct Poll { u32 stage{}; f32 fraction{}; std::string text; std::vector<Issue> issues; };
    Poll poll();
    void cancel();
    bool cancelled() const;
    bool done() const;
    std::optional<Result<bakes::BakeState>> take_result();   // exactly once, after done()
private:
    struct State;
    std::shared_ptr<State> state_;
};

inline constexpr const char* kStockLightingText = "Stock lighting";
inline constexpr const char* kKeepsGameLightText =
    "This level keeps the game's own light. Only new objects get theirs from the editor, so they may look a little different. "
    "If you move, change or delete a lamp or a wall of the level, its light and shadow stay as they were.";
// A blank map with no bake bound: the preview draws no lightmap (state_lighting.hpp), and Play bakes first.
inline constexpr const char* kNotBakedText = "Not finished yet: finish the lighting to see it";
// A light, sun, environment, material or emission edit hatches no object: this status line is how it shows.
inline constexpr const char* kSettingsChangedText =
    "Lighting out of date - lighting settings changed; press Finish lighting to update everything";
// A bake of a level with no static object to chart: there is no baked lighting to show or to go stale.
inline constexpr const char* kNothingToBakeText = "Nothing to finish: no objects that stand still. Lights still light the game live.";
// A bake whose charted statics are none of the ones the viewport draws (all hidden, say): nothing shown needs it.
inline constexpr const char* kNothingBakedDrawnText = "None of the objects shown here have finished lighting.";

enum class LightingBadge : u8 { Current, Stock, PreviewQuality, Uncalibrated, Stale, ReflectionsStale, Baking,
                                Failed, NoDxr, Approximate, CustomMap };
// The badge text of a bake on a derived row that misses the parity gate: "Approximate lighting (fit error 1.3 EV)".
std::string approximate_lighting_text(f32 fit_error_ev);
struct BakeStatus {
    LightingBadge badge{LightingBadge::Stock};
    bool stopping{};                             // Baking, but stopped: it ends at its next step and changes nothing
    bakes::StaleSummary stale;
    std::optional<f32> progress;
    std::string text;
    std::string failure_code;                    // the refusal a Failed badge reports, which Issues lists too
    bool can_bake{};                             // V2-1: false while the stale part cannot bake yet; no bake click
    bool checked{};                              // `stale` is a real comparison (false while the stock set is read)
    bool blank_map{};                            // codecs::stock_world_removed: no original lighting to fall back on
    bool keeps_game_light{};                     // ui::keeps_game_light: only the new objects are lit
    bool custom_map{};                           // made from a template: no stock lighting to compare the bake with
    u32 changed_from_stock{};                    // static objects added, moved or removed since the stock level
    std::string unsupported;                     // why the level cannot bake at all, when it cannot
    std::vector<ActorId> unbaked_imports;        // ascending: imports the bound lighting does not cover (unbaked_import_actors)
    std::vector<bakes::InstanceBakeState> surfaces;   // by actor: each static against what ships (surface_states_of)
    std::optional<BakeStage> stage;               // the running bake's stage; unset between stages, waiting, or shown
};
// The stage a running bake's status names (its text leads with kBakeStageNames[stage]); null between stages, while
// it waits for the GPU or once it is being shown.
std::optional<BakeStage> bake_stage_of(const BakeStatus&);
// Each static's SurfaceState against what ships: the bound lighting's inputs, else the stock level's. A lightmap
// that ships stock, or a bake by another baker (every surface NeedsBake), follows shipped_staleness.
std::vector<bakes::InstanceBakeState> surface_states_of(const bakes::LightingFingerprints& now,
                                                        const bakes::LightingFingerprints& stock,
                                                        const std::optional<bakes::LightingFingerprints>& bound_from,
                                                        const bakes::BakeState& bound,
                                                        std::span<const bakes::NodeBounds> bounds = {});
// Current for an actor the status does not list (not a static, or no comparison yet).
bakes::SurfaceState surface_state(const BakeStatus&, ActorId);
// The Inspector's line for a state; empty for Current.
std::string_view surface_state_text(bakes::SurfaceState);
// The badge for a stale summary against `bound`, given which parts this build can bake. Not stale
// reads Stock when nothing is bound, else Uncalibrated, Approximate, PreviewQuality or Current; a
// `custom_map` reads CustomMap where Uncalibrated or Current would, since it has no stock lighting to be
// calibrated against. `unsupported` is why the level cannot bake at all, when it cannot.
BakeStatus stale_status(const bakes::StaleSummary&, bakes::BakeParts enabled, const bakes::BakeState& bound,
                        std::string_view unsupported = {}, bool custom_map = false);
// What ships against `now`: compared with the bound bake's inputs, else the stock level's. A part whose
// inputs equal stock ships stock and is never stale.
// A part the bound bake does not hold ships stock, so it is judged against the stock set, not
// against the map the bake was made from.
// `surfaces` is surface_states_of for the same inputs: the hatch is its out_of_date_actors, the set "out-of-date
// only" bakes.
bakes::StaleSummary shipped_staleness(const bakes::LightingFingerprints& now, const bakes::LightingFingerprints& stock,
                                      const std::optional<bakes::LightingFingerprints>& bound_from, const bakes::BakeState& bound,
                                      std::span<const bakes::InstanceBakeState> surfaces);
// The same with the surface states worked out here, measured from origins (no mesh bounds).
bakes::StaleSummary shipped_staleness(const bakes::LightingFingerprints& now, const bakes::LightingFingerprints& stock,
                                      const std::optional<bakes::LightingFingerprints>& bound_from, const bakes::BakeState& bound);
// "Bake new objects only" with nothing new: why it bakes nothing and what is out of date instead; empty when
// `stale` lists a static the bound lighting has no data for.
std::string nothing_new_reason(const bakes::StaleSummary& stale);
// The Issues panel's view of a status (VAL.CARRIED.STALE): unknown until the status is a real comparison.
model::BakeDelta bake_delta_of(const BakeStatus&, bakes::BakeParts enabled);
std::string unsupported_level_text(std::string_view reason);   // a stock-derived map's Warning
std::string unsupported_blank_text(std::string_view reason);   // a blank map's BAKE.UNSUPPORTED
// The explicit Bake's BAKE.NO_DXR refusal on a PC without a DXR 1.1 device.
std::string no_dxr_bake_text();
// Whether this PC has a DXR 1.1 device, read once (the forced-tier test seam answers without a device).
bool machine_can_bake();
// Test seam: false makes BakePipeline::support skip the machine check (A8's must-fail).
void set_machine_bake_check(bool on) noexcept;
// BAKE.VOLUMES.IMPLAUSIBLE: the baked volumes failed G-V2, so the stock ones ship; `why` is its first failure.
// On a blank map the bake stops instead (Blocking): its stock volumes lit the world it removed.
// G-V2's reference for `inputs`' volumes (volume_gate.hpp): the two halves at kGateReferenceScale x
// the preset's samples and the preset at its two repeat seeds. Refuses as bake_volumes does.
Result<bakes::VolumeReference> bake_volume_reference(render::GpuBaker&, const bakes::BakeInputs&, const bakes::LightTree&,
                                                     render::BakeProgress&, const std::atomic<bool>& cancel);
std::string volumes_refused_text(std::string_view why);
std::string blank_volumes_refused_text(std::string_view why);
// A blank map that ships no baked volumes ships bakes::encode_sky_volumes' instead (BAKE.VOLUMES_SKY). The
// sentence says why: no lighting bake yet, or a bake that left the volumes out.
std::string blank_sky_volumes_text(bool lighting_baked);
// The level's volume grids lit by its sky alone, for a blank map whose export carries no baked volumes. CPU.
Result<std::shared_ptr<const bakes::LightingArtifacts>> blank_map_sky_volumes(const model::Document&, const std::string& level,
                                                                             const std::filesystem::path& corpus,
                                                                             const model::CarriedSet& carried);
inline constexpr const char* kReflectionsOriginalText =
    "Reflections show the original level - the map's own are not accurate enough yet (Lighting options: "
    "reflections replaces them)";
inline constexpr const char* kQuickPreviewText = "Rough lighting - Play and Export make the full version";
inline constexpr const char* kCustomMapLightingText = "Lighting finished - own map, no original lighting to compare with";

class BakeController {                           // UI thread only; owned by EditorController
public:
    BakeController(EditorSession&, render::PreviewRenderer& viewport, std::shared_ptr<BakeCache>);
    BakeController(EditorSession&, render::PreviewRenderer& viewport, std::shared_ptr<BakeCache>,
                   std::shared_ptr<BakePipeline>, bakes::BakeParts enabled);
    ~BakeController();
    void on_document_changed();                  // arms the 250 ms debounce
    // The same, told what changed: a move then re-hashes only the instances, not the level's resources.
    void on_document_changed(std::span<const model::SceneDelta> edits);
    void tick();                                 // debounce -> fingerprints -> status; polls the job; binds a finished state
    const BakeStatus& status() const noexcept;
    Status request(BakeRequest);                 // refuses while a job runs or without DXR (plain sentence)
    bool cancel();                               // false: nothing left to stop, the finished lighting is about to show
    bakes::BakeState bound() const;              // what the viewport shows now
    bool has_bound_lighting() const noexcept;    // bound().lighting, without the copy: cheap enough for every frame
    // Stores the bound bake, if it is a bake of the map as it stands, in `to` and indexes it there:
    // the first Save moves the cache from the user's folder to the project's.
    Status carry_bound_to(BakeCache& to) const;
    // What Play and Export need from the controller: the bound state, the stock set and the cache.
    void fill_snapshot(ExportSnapshot&) const;
    bool prewarming() const noexcept;
    bool reading_stock() const noexcept;        // the open level's stock set is not read yet; nothing ships without it
    const std::optional<Diagnostic>& stock_problem() const noexcept;   // why it could not be read
    // The status as the Issues panel reads it (VAL.CARRIED.STALE); unknown while an edit waits for its check.
    model::BakeDelta verdict() const;
    bool still_ending() const noexcept;          // a stopped run is over for the user, but its worker has not returned
    bool looking_up() const noexcept;            // an edit's cache lookup is running on a worker
    bool finding_lighting() const noexcept;      // a worker still looks for the open map's finished lighting in the cache
    // What this controller bakes with; Play and Export take the same, so every path agrees on
    // which parts can bake (V2-1).
    bakes::BakeParts parts() const noexcept;
    // Whether the open level can bake; unset until read, and read only when it decides the parts.
    const std::optional<BakeSupport>& support() const noexcept;
    // BAKE.UNSUPPORTED while the open map is blank and its level cannot bake.
    std::optional<Diagnostic> parts_refusal() const;
    const std::shared_ptr<BakePipeline>& pipeline() const noexcept;
    // The set the last finished bake fitted to a level with no probes (BAKE.PROBE.EMPTY), once; the shell places it.
    std::shared_ptr<const bakes::ProbeSet> take_fitted_probes();
private:
    struct State;
    std::unique_ptr<State> state_;
    BakeStatus status_;
};

}  // namespace echo::ui

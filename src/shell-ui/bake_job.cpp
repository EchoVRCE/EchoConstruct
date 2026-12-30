#include <ui/bake_job.hpp>
#include <ui/game_names.hpp>
#include <ui/id_name_snapshot.hpp>
#include <ui/job_failure.hpp>
#include <ui/level_sources.hpp>
#include <ui/level_verdicts.hpp>
#include <ui/probe_bake.hpp>
#include <ui/mesh_source.hpp>
#include <ui/state_lighting.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/quest/quest_stage.hpp>
#include <echo/renderer/d3d12_select.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <condition_variable>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <mutex>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_set>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <echo/assembler/bake_stage.hpp>
#include <echo/bakes/probe_set.hpp>
#include <echo/bakes/bake.hpp>
#include <echo/bakes/bake_inputs.hpp>
#include <echo/bakes/chart_plan.hpp>
#include <echo/bakes/gi_fit.hpp>
#include <echo/bakes/probe_set.hpp>
#include <echo/bakes/volume_gate.hpp>
#include <echo/bakes/volume_bake.hpp>
#include <echo/codecs/bc_decode.hpp>
#include <echo/codecs/bc_encoder.hpp>
#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/foundation/gpu_guard.hpp>
#include <echo/renderer/bake.hpp>
#include <echo/renderer/preview.hpp>
#include <ui/lighting_derivation.hpp>
#include <ui/lighting_fit.hpp>
#include <ui/session.hpp>

#include "bake_device.hpp"

namespace echo {
// placement_stage.cpp; bake_stage.hpp does not declare it yet.
std::vector<std::string> statics_needing_lightmap_rebake(const model::Document&);
}  // namespace echo

namespace echo::ui::detail {
bool g_lightuv_rebake_refuses = false;   // bake6_tests' lightuv-refuse must-fail: unfit stock rows are not re-baked
bool g_probe_empty_refuses = false;      // bake6_tests' probe-empty must-fail: a level with no probes is not fitted
}  // namespace echo::ui::detail

namespace echo::ui {
namespace {

// A poll that names no stage: stopping, or waiting for the GPU.
constexpr u32 kNoStage = static_cast<u32>(std::size(kBakeStageNames));

Result<bakes::BakeState> refused(std::vector<Diagnostic> diagnostics) {
    return Result<bakes::BakeState>(std::move(diagnostics));
}

template <class T>
std::vector<Diagnostic> diagnostics_of(const Result<T>& result) {
    return {result.diagnostics().begin(), result.diagnostics().end()};
}

Result<std::unique_ptr<bakes::LevelSources>> level_sources_for(const std::filesystem::path& corpus, const std::string& level,
                                                               const model::CarriedSet& carried) {
    if (corpus.empty()) {
        return Result<std::unique_ptr<bakes::LevelSources>>(std::vector<Diagnostic>{
            {Severity::Blocking, "BAKE.NO_CORPUS", "Finishing the lighting needs the unpacked game files, and there are none yet. Set the game folder in Settings > Game.",
             level, {}}});
    }
    return Result<std::unique_ptr<bakes::LevelSources>>(std::make_unique<CorpusLevelSources>(corpus, carried));
}

Result<std::unique_ptr<bakes::LevelSources>> level_sources_for(const ExportSnapshot& snapshot) {
    return level_sources_for(snapshot.corpus, snapshot.level, snapshot.carried);
}

// The level's law (LevelFacts::law) and nothing else; a level with none bakes on the global law, Uncalibrated.
// A law that does not parse is refused, never replaced.
Result<bakes::LightAssignment> level_law(const model::Document& doc) {
    const std::string& law = doc.level.law;
    return law.empty() ? global_light_law() : bakes::parse_assignment(law);
}

// extract_corpus names its folder after the game manifest it came from (<cache>\<manifest>); any
// other folder name keys by a hash of that name, so no corpus keys as 0.
u64 corpus_id_of(std::filesystem::path corpus) {
    if (!corpus.has_filename()) corpus = corpus.parent_path();
    const std::string name = echo::path_utf8(corpus.filename());
    u64 manifest = 0;
    const auto [end, error] = std::from_chars(name.data(), name.data() + name.size(), manifest, 16);
    if (name.size() == 16 && error == std::errc{} && end == name.data() + name.size()) return manifest;
    u64 hash = 14695981039346656037ull;
    for (const unsigned char c : name) hash = (hash ^ c) * 1099511628211ull;
    return hash;
}

// data/bake_calibration.tsv (BAKE design 4.3.6): bake/ beside the executable, where the build copies it,
// else data/ in the source checkout above it (the test binaries). Neither: every level bakes
// Uncalibrated, and the lighting badge says so.
std::string calibration_table() {
    const std::filesystem::path path = calibration_table_path();
    if (!path.empty()) {
        std::ifstream file(path, std::ios::binary);
        if (file) return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    }
    return {};
}

Diagnostic stock_unreadable(const ExportSnapshot& snapshot, const std::string& why) {
    return {Severity::Blocking, "BAKE.NO_STOCK",
            "The original lighting of " + snapshot.level + " could not be read (" + why
                + "), so the editor cannot tell whether the lighting is current. Check the game files in Settings.",
            snapshot.level, {}};
}

// The unedited stock level `snapshot` was opened from. The session's whole name table goes along: a
// level whose parent is one of the recovered names opens only with the roster beside the symbol pool.
Status open_unedited(EditorSession& stock, const ExportSnapshot& snapshot) {
    if (snapshot.corpus.empty()) return Status({stock_unreadable(snapshot, "this session has no game files")});
    stock.use_names(snapshot.names);
    // With today's values an older map would differ from its level by every lamp added since, and read as out of date.
    stock.set_solved_lighting_dir(solved_lighting_dir_of(stock.solved_lighting_dir(), snapshot.level, snapshot.document));
    const Status opened = snapshot.files_root.empty() ? stock.open_stock_level(snapshot.corpus, snapshot.level)
                                                      : stock.open_quest_stage(snapshot.corpus, snapshot.files_root, snapshot.level);
    if (opened.ok() && stock.is_open()) return Status{};
    return Status({stock_unreadable(snapshot, opened.diagnostics().empty() ? std::string("the level did not open")
                                                                            : opened.diagnostics().front().message)});
}

Result<bakes::BakeInputs> gather_as_is(const ExportSnapshot& snapshot, bakes::BakeSettings settings, const bakes::StockState& stock) {
    // The lighting fit's unit-source bakes stay at the law's own settings, whatever the project bakes at.
    if (!snapshot.bake_level_law) settings.final_quality = snapshot.bake_quality;
    settings.read_stock_page = stock.read_page;
    Result<std::unique_ptr<bakes::LevelSources>> sources = level_sources_for(snapshot);
    if (!sources.ok()) return Result<bakes::BakeInputs>(diagnostics_of(sources));
    Result<bakes::LightAssignment> assignment = snapshot.bake_level_law ? level_law(snapshot.document) : bake_law(snapshot.document);
    if (!assignment.ok()) return Result<bakes::BakeInputs>(diagnostics_of(assignment));
    Result<bakes::BakeInputs> gathered = bakes::gather_bake_inputs(
        snapshot.document, *sources.value(), settings, assignment.value());
    if (!gathered.ok()) return gathered;
    bakes::BakeInputs& in = gathered.value();
    // The layers the stock solve had loaded (the war room under a combat map) shadow and bounce light here too,
    // each read through its own level's files.
    bakes::BakeSettings occluder_settings = settings;
    occluder_settings.occluders_only = true;
    for (const BakeLayer& layer : snapshot.bake_layers) {
        if (layer_mutant("bake-ignores-layers")) break;
        Result<std::unique_ptr<bakes::LevelSources>> layer_sources = level_sources_for(snapshot.corpus, layer.name, layer.carried);
        Result<bakes::BakeInputs> occluders = layer_sources.ok()
            ? bakes::gather_bake_inputs(*layer.doc, *layer_sources.value(), occluder_settings, assignment.value())
            : Result<bakes::BakeInputs>(diagnostics_of(layer_sources));
        if (!occluders.ok()) {
            std::vector<Diagnostic> why = diagnostics_of(occluders);
            why.insert(why.begin(), Diagnostic{Severity::Blocking, "BAKE.LAYER",
                                               "The lighting includes " + layer.name + ", and it could not be read. "
                                               "Leave it out of the lighting to finish without it.",
                                               layer.name, {}});
            return Result<bakes::BakeInputs>(std::move(why));
        }
        bakes::add_occluder_layer(in, occluders.value(), layer.level);
    }
    if (!snapshot.bake_layers.empty()) in.keys = bakes::bake_keys(in);
    // A blank map, or one whose every lit object is new, that recorded no density: new charts follow the source level's.
    if (!settings.geometry_only && !(in.stock.texels_per_metre > 0.f) && !in.instances.empty()) {
        EditorSession source;
        if (open_unedited(source, snapshot).ok()) {
            Result<codecs::ChartDensity> measured = measure_chart_density(snapshot_for_export(source));
            if (measured.ok()) {
                in.stock.texels_per_metre = measured.value().texels_per_metre;
                in.stock.pad_texels = measured.value().pad_texels;
            } else if (!measured.diagnostics().empty() && measured.diagnostics().front().code == "BAKE.CHART.DENSITY") {
                // The source was never baked either: new charts follow the typical stock level.
                in.stock.texels_per_metre = bakes::kTypicalStockTexelsPerMetre;
                in.stock.pad_texels = bakes::kTypicalStockPadTexels;
            }
            in.keys = bakes::bake_keys(in);
        }
    }
    in.level = snapshot.level;
    in.map_name = snapshot.level;
    in.corpus_id = corpus_id_of(snapshot.corpus);
    in.stock_state = stock;
    return gathered;
}

}  // namespace

Result<bakes::LightAssignment> global_light_law() { return bakes::calibration_for("*", calibration_table()); }

std::filesystem::path calibration_table_path() {
    wchar_t exe[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH) == 0) return {};
    const std::filesystem::path dir = std::filesystem::path(exe).parent_path();
    std::vector<std::filesystem::path> candidates{dir / "bake" / "bake_calibration.tsv"};
    std::filesystem::path up = dir;
    for (int level = 0; level < 6 && up.has_relative_path(); ++level, up = up.parent_path()) {
        candidates.push_back(up / "data" / "bake_calibration.tsv");
    }
    std::error_code ec;
    for (const std::filesystem::path& candidate : candidates)
        if (std::filesystem::is_regular_file(candidate, ec)) return candidate;
    return {};
}

Result<bakes::LightAssignment> bake_law(const model::Document& doc) {
    if (!doc.level.law.empty()) {
        Result<bakes::LightAssignment> row = bakes::parse_assignment(doc.level.law);
        if (!row.ok() || bakes::is_derived_row(row.value()) || bakes::is_fitted_row(row.value()) || bakes::is_template_row(row.value()))
            return row;
    }
    return global_light_law();
}

std::string bake_law_label(const model::Document& doc) {
    const Result<bakes::LightAssignment> law = bake_law(doc);
    if (law.ok() && bakes::is_fitted_row(law.value())) return "law: fitted";
    if (law.ok() && bakes::is_template_row(law.value())) return "law: template";
    return law.ok() && bakes::is_derived_row(law.value()) ? "law: derived(stock)" : "law: universal";
}

Result<codecs::ChartDensity> measure_chart_density(const ExportSnapshot& stock) {
    using R = Result<codecs::ChartDensity>;
    Result<bakes::BakeInputs> in = gather_as_is(stock, bakes::BakeSettings{bakes::BakeQuality::Preview, true}, {});
    if (!in.ok()) return R(diagnostics_of(in));
    const bakes::StockChartMetrics metrics = bakes::measure_stock_charts(in.value());
    if (metrics.rows_measured == 0 || !(metrics.texels_per_metre > 0.f)) {
        return R(std::vector<Diagnostic>{{Severity::Blocking, "BAKE.CHART.DENSITY",
                                          stock.level + " has no original lighting to take the level of detail from.", stock.level, {}}});
    }
    return codecs::ChartDensity{metrics.texels_per_metre, metrics.pad_texels};
}

Result<bakes::BakeInputs> gather_layout(const ExportSnapshot& snapshot) {
    return gather_as_is(snapshot, bakes::BakeSettings{bakes::BakeQuality::Preview, true}, {});
}

BakeSupport bake_support(const ExportSnapshot& snapshot) {
    EditorSession stock;
    if (Status opened = open_unedited(stock, snapshot); !opened.ok()) return {false, opened.diagnostics().front().message};
    const Result<bakes::BakeInputs> gathered = gather_as_is(snapshot_for_export(stock), bakes::BakeSettings{}, {});
    if (gathered.ok()) {
        const LevelParts parts = level_parts(snapshot.corpus, snapshot.level);
        return {true, {}, parts.volumes, parts.reflections};
    }
    const auto diags = gathered.diagnostics();
    return {false, diags.empty() ? std::string("the level could not be read") : diags.front().message};
}

Result<bakes::BakeInputs> BakePipeline::gather(const ExportSnapshot& snapshot, bakes::BakeQuality quality,
                                               const bakes::StockState& stock) {
    return gather_as_is(snapshot, bakes::BakeSettings{quality}, stock);
}

bakes::BakeKeys BakePipeline::keys(const bakes::BakeInputs& inputs) { return bakes::bake_keys(inputs); }

GpuLockedPipeline::GpuLockedPipeline(std::shared_ptr<BakePipeline> inner, const char* job_name, const std::atomic<bool>& give_up,
                                     std::function<void()> on_wait)
    : inner_(std::move(inner)), job_name_(job_name), give_up_(give_up), on_wait_(std::move(on_wait)) {}

GpuLockedPipeline::~GpuLockedPipeline() = default;

bool GpuLockedPipeline::held() const noexcept { return job_ && job_->held(); }

bool GpuLockedPipeline::hold_gpu() {
    if (!asked_) {
        asked_ = true;
        job_ = std::make_unique<gpusafe::HeavyGpuJob>(job_name_, gpusafe::GpuJobKind::Exclusive, &give_up_, on_wait_);
    }
    return job_->held();
}

Result<bakes::BakeInputs> GpuLockedPipeline::gather(const ExportSnapshot& snapshot, bakes::BakeQuality quality, const bakes::StockState& stock) {
    return inner_->gather(snapshot, quality, stock);
}
bakes::BakeKeys GpuLockedPipeline::keys(const bakes::BakeInputs& inputs) { return inner_->keys(inputs); }
Result<bakes::LightingArtifacts> GpuLockedPipeline::bake_lighting(const bakes::BakeInputs& inputs, render::BakeProgress& progress,
                                                                  const std::atomic<bool>& cancel) {
    if (!hold_gpu()) return Result<bakes::LightingArtifacts>(std::vector<Diagnostic>{});
    return inner_->bake_lighting(inputs, progress, cancel);
}
Result<bakes::LightingArtifacts> GpuLockedPipeline::rebake_lighting(const bakes::BakeInputs& inputs, const bakes::LightmapRebake& rebake,
                                                                    const bakes::LightingArtifacts& base, render::BakeProgress& progress,
                                                                    const std::atomic<bool>& cancel) {
    if (!hold_gpu()) return Result<bakes::LightingArtifacts>(std::vector<Diagnostic>{});
    return inner_->rebake_lighting(inputs, rebake, base, progress, cancel);
}
Result<bakes::ProbeArtifacts> GpuLockedPipeline::bake_probes(const ExportSnapshot& snapshot, const bakes::BakeInputs& inputs,
                                                             const bakes::LightingArtifacts* lighting, render::BakeProgress& progress,
                                                             const std::atomic<bool>& cancel) {
    if (!hold_gpu()) return Result<bakes::ProbeArtifacts>(std::vector<Diagnostic>{});
    return inner_->bake_probes(snapshot, inputs, lighting, progress, cancel);
}
Result<bakes::LightingFingerprints> GpuLockedPipeline::stock_fingerprints(const ExportSnapshot& snapshot) {
    return inner_->stock_fingerprints(snapshot);
}
bool GpuLockedPipeline::light_map_empty(const ExportSnapshot& snapshot) { return inner_->light_map_empty(snapshot); }
Status GpuLockedPipeline::bind(render::PreviewRenderer& preview, const bakes::BakeState& state) { return inner_->bind(preview, state); }
std::unique_ptr<PendingBind> GpuLockedPipeline::begin_bind(render::PreviewRenderer& preview, const bakes::BakeState& state) {
    return inner_->begin_bind(preview, state);
}
BakeSupport GpuLockedPipeline::support(const ExportSnapshot& snapshot) { return inner_->support(snapshot); }

// Its own device for now: sharing the viewport's is BK13a's wiring.
Result<Microsoft::WRL::ComPtr<ID3D12Device>> bake_device() {
    using Microsoft::WRL::ComPtr;
    ComPtr<IDXGIFactory4> factory;
    gpusafe::hold_for_process();
    render::enable_bake_dred();
    const bool validate = render::d3d12_enable_validation();
    if (SUCCEEDED(CreateDXGIFactory2(validate ? DXGI_CREATE_FACTORY_DEBUG : 0, IID_PPV_ARGS(&factory))) && render::d3d12_use_warp()) {
        ComPtr<ID3D12Device> device;
        if (SUCCEEDED(render::create_warp_device(factory.Get(), &device))) return device;
    } else if (factory) {
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
            DXGI_ADAPTER_DESC1 desc{};
            adapter->GetDesc1(&desc);
            if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) continue;
            ComPtr<ID3D12Device> device;
            if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) continue;
            if (render::guard_validated_shaders(device.Get())) return device;
            return Result<ComPtr<ID3D12Device>>(std::vector<Diagnostic>{
                {Severity::Blocking, "BAKE.GBV", "GPU-based validation is on but its guarded mode could not be set; the bake device was not used.", {}, {}}});
        }
    }
    return Result<ComPtr<ID3D12Device>>(std::vector<Diagnostic>{
        {Severity::Blocking, "BAKE.NO_DXR", "Finishing the lighting needs a Direct3D 12 graphics card; none was found.", {}, {}}});
}

static Diagnostic cancelled() { return {Severity::Blocking, "BAKE.CANCELLED", "Finishing the lighting was stopped.", {}, {}}; }

Result<bakes::LightingArtifacts> bake_lighting_merged(const bakes::BakeInputs&, const bakes::LightmapRebake*,
                                                      const bakes::LightingArtifacts* base, render::BakeProgress&,
                                                      const std::atomic<bool>& cancel);

Result<bakes::LightingArtifacts> BakePipeline::bake_lighting(const bakes::BakeInputs& inputs, render::BakeProgress& progress,
                                                             const std::atomic<bool>& cancel) {
    return bake_lighting_merged(inputs, nullptr, nullptr, progress, cancel);
}

Result<bakes::LightingArtifacts> BakePipeline::rebake_lighting(const bakes::BakeInputs& inputs, const bakes::LightmapRebake& rebake,
                                                               const bakes::LightingArtifacts& base, render::BakeProgress& progress,
                                                               const std::atomic<bool>& cancel) {
    return bake_lighting_merged(inputs, &rebake, &base, progress, cancel);
}

Result<bakes::LightingArtifacts> bake_lighting_merged(const bakes::BakeInputs& inputs, const bakes::LightmapRebake* rebake,
                                                      const bakes::LightingArtifacts* base, render::BakeProgress& progress,
                                                      const std::atomic<bool>& cancel) {
    using R = Result<bakes::LightingArtifacts>;
    auto lap_start = std::chrono::steady_clock::now();
    const auto lap_ms = [&lap_start] {
        const auto now = std::chrono::steady_clock::now();
        const double ms = std::chrono::duration<double, std::milli>(now - lap_start).count();
        lap_start = now;
        return ms;
    };
    const auto log_lap = [&lap_ms](const char* what) {
        char line[160];
        std::snprintf(line, sizeof line, "%s: %.0f ms", what, lap_ms());
        render::log_bake_line(line);
    };
    Result<bakes::ChartPlan> plan = gpusafe::cpu_step([&] { return bakes::plan_charts(inputs); });
    if (!plan.ok()) return R(diagnostics_of(plan));
    log_lap("chart plan");
    if (cancel) return R({cancelled()});
    const bakes::LightTree tree = gpusafe::cpu_step([&] { return bakes::build_light_tree(inputs); });
    log_lap("light tree");
    if (cancel) return R({cancelled()});
    Result<Microsoft::WRL::ComPtr<ID3D12Device>> device = bake_device();
    if (!device.ok()) return R(diagnostics_of(device));
    Result<std::unique_ptr<render::GpuBaker>> baker = render::GpuBaker::create(device.value().Get());
    if (!baker.ok()) return R(diagnostics_of(baker));
    log_lap("bake device and pipelines");
    if (cancel) return R({cancelled()});
    const auto enter = [&progress](BakeStage stage) {
        progress.total = 0;   // first: the count of the stage before must not show under this one's name
        progress.done = 0;
        progress.stage = stage;
    };
    enter(kStageLighting);
    Result<bakes::RawLighting> raw = rebake != nullptr ? baker.value()->rebake_lighting(inputs, plan.value(), tree, *rebake, progress, cancel)
                                                       : baker.value()->bake_lighting(inputs, plan.value(), tree, progress, cancel);
    if (!raw.ok()) return R(diagnostics_of(raw));
    log_lap("lightmaps");
    if (cancel) return R({cancelled()});
    // No baked volumes leaves the stock ones in the export (encode_lighting keeps the block empty).
    bakes::RawVolumes volumes;
    std::optional<Diagnostic> volumes_refused;
    if (inputs.bake_volumes && (inputs.blank_map || !inputs.volumes.empty())) {   // a blank map without volumes is still refused
        Result<bakes::RawVolumes> baked = baker.value()->bake_volumes(inputs, tree, progress, cancel, bakes::kGateShippedSeed);
        if (!baked.ok()) return R(diagnostics_of(baked));
        log_lap("volumes");
        enter(kStageEncoding);
        std::vector<std::string> failures =
            gpusafe::cpu_step([&] { return bakes::broken_volumes(inputs, raw.value(), baked.value()); });
        if (failures.empty() && bakes::volume_reference_check()) {
            render::BakeProgress not_shown;
            Result<bakes::VolumeReference> reference = bake_volume_reference(*baker.value(), inputs, tree, not_shown, cancel);
            if (!reference.ok()) return R(diagnostics_of(reference));
            log_lap("volume reference (4 bakes)");
            const bakes::VolumeGateReport gate =
                gpusafe::cpu_step([&] { return bakes::check_volume_plausibility(inputs, baked.value(), reference.value()); });
            render::log_bake_line("volume check: " + bakes::volume_gate_summary(gate));
            failures = gate.failures;
        }
        log_lap("volume check");
        if (failures.empty()) {
            volumes = std::move(baked.value());
        } else if (inputs.blank_map) {
            return R(std::vector<Diagnostic>{
                {Severity::Blocking, "BAKE.VOLUMES.IMPLAUSIBLE", blank_volumes_refused_text(failures.front()), {}, {}}});
        } else {
            volumes_refused = Diagnostic{Severity::Warning, "BAKE.VOLUMES.IMPLAUSIBLE", volumes_refused_text(failures.front()), {}, {}};
        }
    }
    Result<std::unique_ptr<codecs::BcEncoder>> encoder = render::make_gpu_bc_encoder(device.value().Get());
    if (!encoder.ok()) return R(diagnostics_of(encoder));
    log_lap("BC encoder");
    if (cancel) return R({cancelled()});
    // Timed here: the bakes module is in the export path, where ambient-input-ban forbids reading a clock.
    const auto encode_start = std::chrono::steady_clock::now();
    Result<bakes::LightingArtifacts> encoded = bakes::encode_lighting(raw.value(), volumes, inputs, plan.value(), *encoder.value(), base);
    if (encoded.ok()) {
        const gpusafe::CpuStepScope cpu_only;
        const std::chrono::duration<double, std::milli> took = std::chrono::steady_clock::now() - encode_start;
        encoded.value().report.stages.push_back({"encode", took.count()});
        log_lap("encode");
        if (volumes_refused) encoded.value().report.warnings.push_back(*volumes_refused);
        for (Diagnostic& d : bakes::unbaked_in_game_warnings(inputs, plan.value())) encoded.value().report.warnings.push_back(std::move(d));
        auto lightmaps = std::make_shared<bakes::LightmapBase>();
        lightmaps->raw = std::move(raw.value());
        lightmaps->raw.report = {};
        lightmaps->raw.from_base.clear();
        lightmaps->raw.from_stock.clear();
        lightmaps->nodeids.reserve(inputs.instances.size());
        for (const bakes::BakeInstance& inst : inputs.instances) lightmaps->nodeids.push_back(inst.nodeid);
        encoded.value().lightmaps = std::move(lightmaps);
    }
    return encoded;
}

Result<bakes::ProbeArtifacts> BakePipeline::bake_probes(const ExportSnapshot& snapshot, const bakes::BakeInputs& inputs,
                                                        const bakes::LightingArtifacts* lighting, render::BakeProgress& progress,
                                                        const std::atomic<bool>& cancel) {
    return bake_level_probes(snapshot, inputs, lighting, progress, cancel);
}

namespace {
std::atomic<bool> g_machine_check{true};
}  // namespace

void set_machine_bake_check(bool on) noexcept { g_machine_check = on; }

bool machine_can_bake() {
    if (render::bake_tier_forced()) return render::device_can_bake(nullptr);
    static const bool can = [] {
        const Result<Microsoft::WRL::ComPtr<ID3D12Device>> device = bake_device();
        // Only "no device" means no DXR; any other refusal is the bake's to report.
        if (!device.ok()) return device.diagnostics().front().code != "BAKE.NO_DXR";
        return render::device_can_bake(device.value().Get());
    }();
    return can;
}

BakeSupport BakePipeline::support(const ExportSnapshot& snapshot) {
    if (g_machine_check && !machine_can_bake()) return {false, std::string(kNoRayTracingGpu), false, false, true};
    static std::mutex mutex;
    static std::map<std::pair<std::string, std::filesystem::path>, BakeSupport> known;
    const std::pair key{snapshot.level, snapshot.corpus};
    {
        const std::lock_guard lock(mutex);
        if (auto it = known.find(key); it != known.end()) return it->second;
    }
    BakeSupport support = gpusafe::cpu_step([&] { return bake_support(snapshot); });
    const std::lock_guard lock(mutex);
    return known.emplace(key, std::move(support)).first->second;
}

std::string unsupported_level_text(std::string_view reason) {
    if (reason == kNoRayTracingGpu)
        return "Lighting not finished: this PC's graphics card has no ray tracing. Export and Play keep the level's original lighting";
    return "This level's lighting can't be redone (" + std::string(reason) + "); the export keeps the original lighting";
}

Result<bakes::VolumeReference> bake_volume_reference(render::GpuBaker& baker, const bakes::BakeInputs& inputs,
                                                     const bakes::LightTree& tree, render::BakeProgress& progress,
                                                     const std::atomic<bool>& cancel) {
    using R = Result<bakes::VolumeReference>;
    bakes::VolumeReference reference;
    const bakes::BakeInputs dense = gpusafe::cpu_step([&] { return bakes::reference_inputs(inputs); });
    for (int k = 0; k < 2; ++k) {
        Result<bakes::RawVolumes> half = baker.bake_volumes(dense, tree, progress, cancel, bakes::kGateReferenceSeeds[k]);
        if (!half.ok()) return R(diagnostics_of(half));
        reference.half[k] = std::move(half.value());
        Result<bakes::RawVolumes> repeat = baker.bake_volumes(inputs, tree, progress, cancel, bakes::kGateRepeatSeeds[k]);
        if (!repeat.ok()) return R(diagnostics_of(repeat));
        reference.repeat[k] = std::move(repeat.value());
    }
    return reference;
}

std::string volumes_refused_text(std::string_view why) {
    return "Players and moving objects keep the original level's light: the new light looked wrong ("
           + std::string(why) + ")";
}

std::string blank_volumes_refused_text(std::string_view why) {
    return "Stopped: the light for players and moving objects on this blank map looked wrong ("
           + std::string(why) + "). The original level's light was made for the world this map removed, so they are not used instead";
}

std::string blank_sky_volumes_text(bool lighting_baked) {
    if (lighting_baked)
        return "The map's lighting is in, except on players and moving objects: they use flat sky light, because this blank map's "
               "lighting left them out (turn on the part for moving objects and finish the lighting). The original level's light was "
               "made for the world this map removed, so it is not used";
    return "There is no finished lighting in this map's file: players and moving objects use flat sky light too. Finish the "
           "lighting and export with the Export button. The original level's light was made for the world this blank map removed, "
           "so it is not used";
}

Result<std::shared_ptr<const bakes::LightingArtifacts>> blank_map_sky_volumes(const model::Document& doc, const std::string& level,
                                                                             const std::filesystem::path& corpus,
                                                                             const model::CarriedSet& carried) {
    using R = Result<std::shared_ptr<const bakes::LightingArtifacts>>;
    Result<std::unique_ptr<bakes::LevelSources>> sources = level_sources_for(corpus, level, carried);
    if (!sources.ok()) return R(diagnostics_of(sources));
    Result<bakes::LightAssignment> assignment = global_light_law();
    if (!assignment.ok()) return R(diagnostics_of(assignment));
    bakes::BakeSettings settings{bakes::BakeQuality::Final};
    settings.geometry_only = true;   // the volumes read no texture
    Result<bakes::BakeInputs> gathered = bakes::gather_bake_inputs(doc, *sources.value(), settings, assignment.value());
    if (!gathered.ok()) return R(diagnostics_of(gathered));
    gathered.value().map_name = level;   // the volume textures' names, as gather_as_is keys a bake's
    const std::unique_ptr<codecs::BcEncoder> encoder = codecs::make_cpu_bc_encoder();
    Result<bakes::LightingArtifacts> sky = bakes::encode_sky_volumes(gathered.value(), *encoder);
    if (!sky.ok()) return R(diagnostics_of(sky));
    return std::make_shared<const bakes::LightingArtifacts>(std::move(sky.value()));
}

std::string unsupported_blank_text(std::string_view reason) {
    if (reason == kNoRayTracingGpu)
        return "Lighting not finished: this PC's graphics card has no ray tracing, and a blank map has no original lighting to keep, "
               "so it can't be exported or played on this PC";
    return "This blank map can't be lit: its source level's lighting can't be finished (" + std::string(reason) + ")";
}

std::string no_dxr_bake_text() {
    return "Lighting not finished: this PC's graphics card has no ray tracing. Finishing the lighting needs DirectX ray tracing (NVIDIA RTX 20-series "
           "or newer, AMD RX 6000 or newer); Export and Play keep the level's original lighting.";
}

namespace {

// bake_parts_for's Warning on a PC without DXR: an explicit bake refuses on it.
bool machine_refused(const Result<bakes::BakeParts>& parts) {
    const auto diagnostics = parts.diagnostics();
    return std::any_of(diagnostics.begin(), diagnostics.end(), [](const Diagnostic& d) { return d.code == "BAKE.NO_DXR"; });
}

}  // namespace

bool bakes_own_reflections(const model::Document& doc) { return bakes::document_probe_set(doc) != nullptr; }

Result<bakes::BakeParts> bake_parts_for(const model::Document& doc, bakes::BakeParts shipped, const BakeSupport& support) {
    const bool blank = codecs::stock_world_removed(doc);
    if (blank && !support.lighting) {
        return Result<bakes::BakeParts>(std::vector<Diagnostic>{
            {Severity::Blocking, "BAKE.UNSUPPORTED", unsupported_blank_text(support.reason), {}, {}}});
    }
    if (blank) {
        shipped.lighting = true;
        // A blank map's own probe set is all the reflections it has: left stock, it would ship its source's cubes.
        shipped.probes = shipped.probes || bakes_own_reflections(doc);
        return shipped;
    }
    if (!support.lighting) return bakes::BakeParts{};
    shipped.volumes = shipped.volumes && support.volumes;
    shipped.probes = shipped.probes && (support.probes || bakes_own_reflections(doc));
    return shipped;
}

bool keeps_game_light(const std::string& level, const model::Document& doc) {
    if (!doc.level.law.empty() || codecs::stock_world_removed(doc)) return false;
    const FitManifest*    manifest = shipped_fit_manifest().manifest;
    const FitManifestRow* row = manifest ? manifest->row(level) : nullptr;
    return row && row->code == kUnusableStockCode;
}

static const std::string& lighting_level(const ExportSnapshot& snapshot) {
    return snapshot.lighting_source.empty() ? snapshot.level : snapshot.lighting_source;
}

bool keeps_game_light(const ExportSnapshot& snapshot) { return keeps_game_light(lighting_level(snapshot), snapshot.document); }

bakes::BakeParts without_kept_light(bakes::BakeParts parts, const std::string& level, const model::Document& doc) {
    if (!keeps_game_light(level, doc)) return parts;
    parts.volumes = false;
    parts.probes = parts.probes && bakes_own_reflections(doc);
    return parts;
}

bool bake_support_matters(const model::Document& doc, bakes::BakeParts shipped) {
    return shipped.lighting || shipped.probes || shipped.volumes || codecs::stock_world_removed(doc);
}

Result<bakes::BakeParts> bake_parts_for(const ExportSnapshot& snapshot, bakes::BakeParts shipped, BakePipeline& pipeline) {
    if (!bake_support_matters(snapshot.document, shipped)) return shipped;
    const BakeSupport support = snapshot.bake_support ? *snapshot.bake_support : pipeline.support(snapshot);
    Result<bakes::BakeParts> parts = bake_parts_for(snapshot.document, shipped, support);
    if (parts.ok()) parts.value() = without_kept_light(parts.value(), lighting_level(snapshot), snapshot.document);
    const bool stock = snapshot.stock_fingerprints
                       && bakes::stock_state(bakes::fingerprints_of(snapshot.document), *snapshot.stock_fingerprints).lightmap_is_stock;
    if (parts.ok() && support.no_dxr && !stock)
        parts.add({Severity::Warning, "BAKE.NO_DXR", unsupported_level_text(support.reason), snapshot.level, {}});
    return parts;
}

Result<bakes::LightingFingerprints> BakePipeline::stock_fingerprints(const ExportSnapshot& snapshot) {
    EditorSession stock;
    if (Status opened = open_unedited(stock, snapshot); !opened.ok()) {
        return Result<bakes::LightingFingerprints>(std::vector<Diagnostic>(opened.diagnostics().begin(), opened.diagnostics().end()));
    }
    bakes::LightingFingerprints prints = bakes::fingerprints_of(stock.document());
    if (Result<std::unique_ptr<bakes::LevelSources>> sources = level_sources_for(snapshot.corpus, snapshot.level, stock.carried()); sources.ok())
        prints.lightmap_empty = bakes::light_map_is_empty(*sources.value());
    return prints;
}

bool BakePipeline::light_map_empty(const ExportSnapshot& snapshot) {
    const Result<std::unique_ptr<bakes::LevelSources>> sources = level_sources_for(snapshot);
    return sources.ok() && bakes::light_map_is_empty(*sources.value());
}

namespace {
// A bake with no static object to chart (an empty level, or only movable and runtime objects) lights nothing,
// and the viewport shows the level unbaked, as the game does.
bool bake_charted_nothing(const bakes::BakeState& state) {
    if (!state.lighting) return false;
    const std::vector<bakes::InstanceChart>& charts = state.lighting->charts.instances;
    return std::none_of(charts.begin(), charts.end(), [](const bakes::InstanceChart& c) { return c.set >= 0; });
}

// bake_bind_blankfuzz_unshown_refuses plants ECHO_BAKE_MUTANT=unshown-refuses: tables that resolve no drawn row
// refuse the bind even when no drawn placement was charted.
bool unshown_refuses_mutant() {
    static const bool planted = [] {
        char value[32]{};
        const DWORD length = GetEnvironmentVariableA("ECHO_BAKE_MUTANT", value, sizeof value);
        return length > 0 && length < sizeof value && std::string_view(value) == "unshown-refuses";
    }();
    return planted;
}

// Run once bound_refusal() accepted the bind: a viewport with GI off then has nothing of this bake to show.
void label_unshown_bake(const bakes::BakeState& state, render::LightmapScene& lightmaps) {
    if (lightmaps.active()) return;
    lightmaps.why = bake_charted_nothing(state) ? kNothingToBakeText : kNothingBakedDrawnText;
    for (Diagnostic& d : lightmaps.diagnostics) {
        if (d.code == "RND.GI.OFF") d.message = lightmaps.why;
    }
}

// The bake itself finished and is cached; only the viewport's GI is off, so what it shows is not this bake.
std::string viewport_refusal(const std::string& why) {
    return "The lighting is finished, but it could not be shown here (" + why + "), so the lighting shown is not current.";
}

// Why a bound bake's lighting cannot be shown as current, empty when it can: the viewport refused its tables,
// or a drawn placement the bake charted resolves none of its rows (it would draw unbaked under a current badge).
// Tables that resolve no drawn row refuse nothing by themselves: when no drawn placement was charted, the
// viewport has nothing of this bake to show. A row with UVs the bake left uncharted (word8 -1, as stock ships
// two dyson props) draws unbaked by design.
std::string bound_refusal(const bakes::BakeState& state, const render::LightmapScene& lightmaps, const render::SceneData& scene) {
    if (!state.lighting || bake_charted_nothing(state)) return {};
    const bakes::ChartPlan& plan = state.lighting->charts;
    std::unordered_set<u64> charted;
    for (const bakes::InstanceChart& chart : plan.instances) {
        if (chart.set < 0) continue;
        for (u32 i = 0; i < chart.span_count && u64{chart.first_span} + i < plan.spans.size(); ++i) {
            charted.insert(plan.spans[chart.first_span + i].bake_id);
        }
    }
    if (!lightmaps.active() && (lightmaps.blocker != render::GiBlocker::SetIndexUnresolved || unshown_refuses_mutant())) {
#ifndef NDEBUG
        std::fprintf(stderr, "BAKE BIND BUG: a bake that charted %zu meshes did not bind: %s\n", charted.size(),
                     lightmaps.why.c_str());
#endif
        return viewport_refusal(lightmaps.why);
    }
    u32 unbound = 0;
    for (const u32 p : lightmaps.lit_unbound_placements) {
        const u64 placed = scene.actor_nodeids[scene.placement_actor[p]];
        const auto lit_as = lightmaps.binding.lit_as.find(placed);
        const u64 actor = lit_as != lightmaps.binding.lit_as.end() ? lit_as->second : placed;
        if (charted.count(codecs::lightmap_mesh_key(placed, 0)) != 0 || charted.count(codecs::lightmap_mesh_key(actor, 0)) != 0) ++unbound;
    }
    if (unbound == 0) return {};
    return viewport_refusal(std::to_string(unbound) + (unbound == 1 ? " lit object has" : " lit objects have")
                            + " no finished lighting it can draw");
}

Status bind_failed(std::string message) {
    return Status(std::vector<Diagnostic>{{Severity::Blocking, "BAKE.FAILED", std::move(message), {}, {}}});
}
}  // namespace

Status BakePipeline::bind(render::PreviewRenderer& viewport, const bakes::BakeState& state) {
    if (viewport_session_ == nullptr || !viewport_session_->is_open()) {
        return bind_failed("No map is open to show the lighting on.");
    }
    render::LightmapScene lightmaps = build_bound_lightmaps(*viewport_session_, state, viewport.scene(), viewport.mesh_scene());
    if (std::string refused = bound_refusal(state, lightmaps, viewport.scene()); !refused.empty()) return bind_failed(std::move(refused));
    label_unshown_bake(state, lightmaps);
    const bool gi_live = lightmaps.active();
    if (Status set = viewport.set_lightmap_scene(std::move(lightmaps)); !set.ok()) return set;
    return apply_game_look(*viewport_session_, gi_live, viewport);
}

std::unique_ptr<PendingBind> BakePipeline::begin_bind(render::PreviewRenderer& viewport, const bakes::BakeState& state) {
    if (viewport_session_ == nullptr || !viewport_session_->is_open()) return nullptr;
    return std::make_unique<PendingBind>(*viewport_session_, viewport, state);
}

struct PendingBind::Built {
    std::atomic<bool>                          done{false};
    std::string                                refused;    // bind()'s "could not show the bake" reason
    bool                                       gi_live{};
    std::shared_ptr<render::PreparedLightmaps> prepared;
};

PendingBind::PendingBind(const EditorSession& viewport_session, render::PreviewRenderer& viewport, const bakes::BakeState& state)
    : session_(viewport_session), viewport_(viewport), built_(std::make_shared<Built>()) {
    worker_ = std::thread([built = built_, &viewport, state, corpus = viewport_session.corpus(),
                           level = viewport_session.settings().level_name, doc = viewport_session.document(),
                           scene = viewport.scene(), mesh = viewport.mesh_scene()] {
        try {
            render::LightmapScene lightmaps = build_bound_lightmaps(corpus, level, doc, state, scene, mesh);
            built->refused = bound_refusal(state, lightmaps, scene);
            if (built->refused.empty()) {
                label_unshown_bake(state, lightmaps);
                built->gi_live = lightmaps.active();
                built->prepared = viewport.prepare_lightmap_scene(std::move(lightmaps));
            }
        } catch (...) {
            built->prepared.reset();
            built->refused = job_failure("Showing the finished lighting", "BAKE.FAILED").message;
        }
        built->done.store(true, std::memory_order_release);
    });
}

PendingBind::~PendingBind() {
    if (worker_.joinable()) worker_.join();
}

bool PendingBind::ready() const noexcept { return built_->done.load(std::memory_order_acquire); }

Status PendingBind::install() {
    if (worker_.joinable()) worker_.join();
    if (!built_->refused.empty()) return bind_failed(built_->refused);
    if (Status set = viewport_.install_lightmap_scene(std::move(built_->prepared)); !set.ok()) return set;
    return apply_game_look(session_, built_->gi_live, viewport_);
}

std::shared_ptr<BakePipeline> editor_bake_pipeline(const EditorSession* viewport_session) {
    return std::make_shared<BakePipeline>(viewport_session);
}

namespace {

void set_quality(bakes::BakeInputs& inputs, bakes::BakeQuality quality, BakePipeline& pipeline) {
    if (inputs.quality == quality && inputs.keys.lighting != model::Sha256{}) return;
    inputs.quality = quality;
    inputs.preset = bakes::preset_for(quality, inputs.final_quality);
    inputs.keys = pipeline.keys(inputs);
}

// Probes capture the lighting this state ships. A partial bake is not the full bake of these inputs, so probes
// captured over it key on it too: a later full bake must not take them.
void key_probes(bakes::BakeInputs& inputs, bakes::BakeQuality quality, BakePipeline& pipeline,
                const bakes::LightingArtifacts* lighting) {
    inputs.quality = quality;
    inputs.preset = bakes::preset_for(quality, inputs.final_quality);
    inputs.keys = pipeline.keys(inputs);
    if (lighting == nullptr || lighting->key == inputs.keys.lighting) return;
    inputs.keys.probes = bakes::partial_probes_key(inputs.keys.probes, lighting->key);
    inputs.keys.lighting = lighting->key;
}

// A part is current only when its key is the key of these inputs; the key covers the quality, so a
// Preview part can never stand in for a Final one.
template <class A>
std::shared_ptr<const A> current(const std::shared_ptr<const A>& part, const model::Sha256& key,
                                 bakes::BakeQuality quality) {
    if (!part || part->key != key || part->quality != quality) return nullptr;
    // A cached selective bake from before BAKESEL can name a kept page without its GPU payload: bake it again.
    if constexpr (std::is_same_v<A, bakes::LightingArtifacts>) {
        if (bakes::missing_page_texture(*part)) return nullptr;
    }
    return part;
}

// Play takes a current part at either quality, Final first; Export takes only Final (4.7).
std::vector<bakes::BakeQuality> acceptable(bakes::BakeQuality min_quality) {
    if (min_quality == bakes::BakeQuality::Final) return {bakes::BakeQuality::Final};
    return {bakes::BakeQuality::Final, bakes::BakeQuality::Preview};
}

template <class A>
std::optional<Diagnostic> mislabelled(const A& baked, const model::Sha256& key, bakes::BakeQuality quality,
                                      const char* part) {
    if (baked.key == key && baked.quality == quality) return std::nullopt;
    return Diagnostic{Severity::Blocking, "BAKE.FAILED",
                      std::string("The ") + part + " lighting was made for an older state of the map, so it was not used. "
                          "Finish the lighting again.", {}, {}};
}

u32 edit_count(const bakes::StaleSummary& stale) {
    return stale.changed_instances + (stale.lights_changed ? 1u : 0u) + (stale.materials_changed ? 1u : 0u)
           + (stale.layers_changed ? 1u : 0u);
}

// Static instances in `now` that `baked` does not have. Both are sorted by nodeid.
u32 added_count(const bakes::LightingFingerprints& now, const bakes::LightingFingerprints& baked) {
    u32 added = 0;
    auto b = baked.instances.begin();
    for (const bakes::InstanceFingerprint& a : now.instances) {
        while (b != baked.instances.end() && b->nodeid < a.nodeid) ++b;
        if (b == baked.instances.end() || b->nodeid != a.nodeid) ++added;
    }
    return added;
}

// The edits since the bound lighting bake, when its charts still place on the props placed now.
std::optional<u32> edits_since_placing_bake(const ExportSnapshot& snapshot, const bakes::LightingFingerprints& now) {
    if (!snapshot.bake.lighting || !snapshot.bake_from) return std::nullopt;
    if (!chart_plan_places(snapshot.document, snapshot.bake.lighting->charts)) return std::nullopt;
    return edit_count(bakes::compare(now, *snapshot.bake_from));
}

// The bake itself succeeded; a cache that could not keep it only costs a re-bake next time.
template <class T>
void keep(Result<T>& result, const Status& stored) {
    for (const Diagnostic& d : stored.diagnostics()) {
        Diagnostic warning = d;
        warning.severity = Severity::Warning;
        result.add(std::move(warning));
    }
}

}  // namespace

std::shared_ptr<const bakes::ProbeSet> fit_empty_probes(bakes::BakeInputs& inputs, std::vector<Diagnostic>& notes) {
    if (!inputs.probes.empty() || detail::g_probe_empty_refuses) return nullptr;
    Result<bakes::ProbeSet> fitted = bakes::fit_probe_set(inputs);
    if (!fitted.ok() || fitted.value().probes.empty()) return nullptr;
    inputs.probes = fitted.value().probes;
    inputs.probe_parallax = fitted.value().parallax;
    const std::size_t n = inputs.probes.size();
    notes.push_back({Severity::Warning, "BAKE.PROBE.EMPTY",
                     "The level had no reflection points, so finishing the lighting placed " + std::to_string(n) + " reflection point"
                         + (n == 1 ? "" : "s") + " to the layout and captured them.",
                     {}, {}});
    return std::make_shared<const bakes::ProbeSet>(std::move(fitted.value()));
}

Result<bakes::BakeState> ensure_bake(const ExportSnapshot& snapshot, bakes::BakeQuality min_quality,
                                     bakes::BakeParts enabled, BakeCache& cache, render::BakeProgress& progress,
                                     const std::atomic<bool>& cancel) {
    return ensure_bake(snapshot, min_quality, enabled, cache, progress, cancel, *editor_bake_pipeline());
}

Result<bakes::BakeState> ensure_bake(const ExportSnapshot& snapshot, bakes::BakeQuality min_quality,
                                     bakes::BakeParts enabled, BakeCache& cache, render::BakeProgress& progress,
                                     const std::atomic<bool>& cancel, BakePipeline& pipeline, const RebakeScope& scope) {
    Result<ShippedBake> shipped = bake_for_ship(snapshot, min_quality, true, enabled, cache, progress, cancel, pipeline, {}, scope);
    if (!shipped.ok()) return refused(diagnostics_of(shipped));
    Result<bakes::BakeState> result{std::move(shipped.value().state)};
    for (const Diagnostic& d : shipped.diagnostics()) result.add(d);
    return result;
}

RebakeScope ship_scope(const ExportSnapshot& snapshot, bool full) {
    if (full || !snapshot.bake.lighting || !snapshot.bake_from || !snapshot.stock_fingerprints) return {};
    // A blank map has no original lighting to protect, and what changed also shades what stands around it.
    if (codecs::stock_world_removed(snapshot.document)) return {};
    const bakes::LightingFingerprints now = lighting_fingerprints(snapshot);
    // A changed light or material marks no object, so only the whole map's lighting takes it in (partial_bake_from).
    if (bakes::level_lighting_changed(now, *snapshot.bake_from)) return {};
    return {bakes::RebakeMode::OutOfDate, {}, surface_states_of(now, *snapshot.stock_fingerprints, snapshot.bake_from, snapshot.bake)};
}

std::string last_bake_note(const ShippedBake& ship) {
    std::string note = "Playing with the last finished lighting (" + std::to_string(ship.edits_since)
                     + (ship.edits_since == 1 ? " edit since" : " edits since");
    if (ship.added_since > 0) note += "; new objects stay dark until you finish the lighting";
    return note + ")";
}

Status wait_for_quest_textures(const ExportSnapshot& snapshot, render::BakeProgress& progress, const std::atomic<bool>& cancel) {
    if (snapshot.files_root.empty()) return {};
    if (const std::shared_ptr<const quest::StageTextureEncoder>& encoder = snapshot.quest_textures; encoder && !encoder->done()) {
        progress.stage = kStageQuestTextures;
        while (!encoder->done()) {
            if (cancel) return Status({cancelled()});
            progress.done  = encoder->progress().textures_done.load(std::memory_order_relaxed);
            progress.total = encoder->progress().textures_total.load(std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
    if (std::optional<Diagnostic> left = texture_stand_ins_left(snapshot)) return Status({*left});
    return {};
}

Result<ShippedBake> bake_for_ship(const ExportSnapshot& snapshot, bakes::BakeQuality min_quality, bool may_bake,
                                  bakes::BakeParts enabled, BakeCache& cache, render::BakeProgress& progress,
                                  const std::atomic<bool>& cancel, BakePipeline& pipeline,
                                  const std::function<void()>& before_blank_map_bake, const RebakeScope& scope) {
    const auto stop = [](std::vector<Diagnostic> diagnostics) { return Result<ShippedBake>(std::move(diagnostics)); };
    Result<ShippedBake> result{ShippedBake{{}, enabled}};
    if (!enabled.lighting && !enabled.probes) return result;
    if (!snapshot.stock_fingerprints) {
        return stop({{Severity::Blocking, "BAKE.NO_STOCK",
                      "The original lighting of this level has not been read yet, so the editor cannot tell what "
                      "changed. Wait for the level to finish opening and try again.", snapshot.level, {}}});
    }
    // Open except around the texture wait and the three pipeline bakes, which wait for the graphics card or its lock.
    std::optional<gpusafe::CpuStepScope> cpu_only(std::in_place);
    const bakes::LightingFingerprints now = lighting_fingerprints(snapshot);
    const bakes::StockState stock = bakes::stock_state(now, *snapshot.stock_fingerprints);
    bool bake_lighting = enabled.lighting && !stock.lightmap_is_stock;
    // Stock lightmap rows past the level's pool cannot ship (PLC.SI.LIGHTUV_SPAN), so the lighting is baked here,
    // on this job, in place of shipping the original.
    std::optional<Diagnostic> unfit_stock_rows;
    if (!detail::g_lightuv_rebake_refuses && enabled.lighting && !snapshot.bake.lighting && (!bake_lighting || !may_bake)) {
        const std::vector<std::string> unfit = statics_needing_lightmap_rebake(snapshot.document);
        if (!unfit.empty()) {
            std::string who;
            for (std::size_t i = 0; i < unfit.size() && i < 8; ++i) who += (i == 0 ? "" : ", ") + unfit[i];
            if (unfit.size() > 8) who += " and " + std::to_string(unfit.size() - 8) + " more";
            unfit_stock_rows = Diagnostic{Severity::Warning, "PLC.SI.LIGHTUV_SPAN",
                                          "The original lighting does not fit " + who + ", so the lighting is finished again before the export.",
                                          snapshot.level, {}};
            result.add(*unfit_stock_rows);
            bake_lighting = true;
            may_bake = true;
        }
    }
    // A capture over stale stock lighting would bake the old layout's light into the new probes.
    const bool bake_probes = enabled.probes && !stock.probes_are_stock && (enabled.lighting || stock.lightmap_is_stock);
    if (!bake_lighting && !bake_probes) return result;
    cpu_only.reset();
    if (Status textures = wait_for_quest_textures(snapshot, progress, cancel); !textures.ok())
        return stop(std::vector<Diagnostic>(textures.diagnostics().begin(), textures.diagnostics().end()));
    cpu_only.emplace();

    progress.stage = kStageGather;
    progress.done = 0;
    progress.total = 0;
    progress.mode = 0;
    // A selective bake before any bake of ours re-lights its targets over the game's original bake.
    bakes::StockState gather_stock = stock;
    const bool only_new = bake_lighting && keeps_game_light(snapshot);
    const bool over_original = bake_lighting && !unfit_stock_rows && scope.mode != bakes::RebakeMode::Full && !snapshot.bake.lighting
                               && !codecs::stock_world_removed(snapshot.document) && !bakes::stock_base_refused_by_mutant();
    gather_stock.read_page = only_new || over_original;
    Result<bakes::BakeInputs> gathered = pipeline.gather(snapshot, min_quality, gather_stock);
    if (!gathered.ok()) return stop(diagnostics_of(gathered));
    if (cancel) return stop({cancelled()});
    bakes::BakeInputs& inputs = gathered.value();
    inputs.bake_volumes = enabled.volumes;
    inputs.keys = {};
    std::shared_ptr<const bakes::ProbeSet> fitted_probes;
    std::vector<Diagnostic> fit_notes;
    if (bake_probes && result.value().parts.probes) fitted_probes = fit_empty_probes(inputs, fit_notes);
    if (gather_stock.read_page && inputs.stock.page.sets > 0) {
        std::vector<u64> pins;
        for (const auto& nodeid : snapshot.document.kept_bakes) pins.push_back(static_cast<u64>(nodeid));
        const std::vector<u8> targets = bakes::stock_base_targets(inputs, only_new ? bakes::RebakeMode::NewOnly : scope.mode,
                                                                          scope.states, scope.selected, pins);
        bakes::keep_stock_except(inputs, targets);
        if (only_new) result.value().state.covers = std::make_shared<const bakes::LightingFingerprints>(now);
        result.value().relit = static_cast<u32>(std::count(targets.begin(), targets.end(), u8{1}));
    }

    ShippedBake& shipped = result.value();
    bakes::BakeState& state = shipped.state;
    if (bake_lighting) {
        for (bakes::BakeQuality q : acceptable(min_quality)) {
            set_quality(inputs, q, pipeline);
            state.lighting = current(snapshot.bake.lighting, inputs.keys.lighting, q);
            if (!state.lighting) state.lighting = current(cache.find_lighting(inputs.keys.lighting), inputs.keys.lighting, q);
            if (state.lighting) break;
        }
        // A bound bake below `min_quality` (a quick preview when Play wants Final) never ships.
        const bool bound_ships = snapshot.bake.lighting && snapshot.bake.lighting->quality >= min_quality;
        if (!state.lighting && !may_bake) {
            if (const std::optional<u32> edits = bound_ships ? edits_since_placing_bake(snapshot, now) : std::nullopt) {
                state.lighting = snapshot.bake.lighting;
                shipped.lighting = PlayLighting::LastBake;
                shipped.edits_since = *edits;
                shipped.added_since = added_count(now, *snapshot.bake_from);
                shipped.parts.probes = false;
            } else if (!codecs::stock_world_removed(snapshot.document)) {
                shipped.lighting = PlayLighting::Original;
                shipped.parts.lighting = false;
                shipped.parts.probes = false;
            } else {
                shipped.lighting = PlayLighting::BlankMapBaked;
                may_bake = true;
                if (before_blank_map_bake) before_blank_map_bake();
            }
        }
        if (!state.lighting && shipped.parts.lighting) {
            set_quality(inputs, min_quality, pipeline);
            std::shared_ptr<const bakes::LightmapBase> base;
            bakes::LightmapRebake rebake;
            const std::shared_ptr<const bakes::LightingArtifacts>& bound = snapshot.bake.lighting;
            if (scope.mode != bakes::RebakeMode::Full && bound && !only_new) {
                // A preview's texels must not ship labelled Final.
                if (bound->quality >= min_quality) base = cache.find_lightmaps(bound->key);
                if (base) {
                    std::vector<u64> pins;
                    for (const auto& nodeid : snapshot.document.kept_bakes) pins.push_back(static_cast<u64>(nodeid));
                    rebake.base = base.get();
                    rebake.retrace = bakes::rebake_targets(inputs, scope.mode, scope.states, scope.selected, base->nodeids, pins);
                    shipped.relit = static_cast<u32>(std::count(rebake.retrace.begin(), rebake.retrace.end(), u8{1}));
                    // Nothing to re-light can still be a change: a deleted object, or one that no longer takes baked light.
                    if (*shipped.relit == 0 && snapshot.bake_from && snapshot.bake_from->kept == now.kept
                        && !bakes::compare(now, *snapshot.bake_from).lighting_stale) {
                        state.lighting = bound;
                        state.covers = std::make_shared<const bakes::LightingFingerprints>(*snapshot.bake_from);
                    } else {
                        inputs.keys.lighting = bakes::partial_lighting_key(inputs.keys.lighting, bound->key, inputs, rebake.retrace);
                        if (snapshot.bake_from) {
                            state.covers = std::make_shared<const bakes::LightingFingerprints>(
                                bakes::partial_bake_from(now, *snapshot.bake_from, inputs, rebake.retrace));
                        }
                        state.lighting = current(cache.find_lighting(inputs.keys.lighting), inputs.keys.lighting, min_quality);
                    }
                } else {
                    result.add({Severity::Warning, "BAKE.REBAKE.FULL",
                                bound->quality < min_quality
                                    ? "The last run was a quick look, so every surface was lit again at full quality."
                                    : "The last finished lighting is no longer on this PC, so every surface was lit again.",
                                {}, {}});
                }
            }
            if (!state.lighting) {
                cpu_only.reset();
                Result<bakes::LightingArtifacts> baked = base ? pipeline.rebake_lighting(inputs, rebake, *snapshot.bake.lighting, progress, cancel)
                                                              : pipeline.bake_lighting(inputs, progress, cancel);
                cpu_only.emplace();
                // A stop that came too late to interrupt anything: the lighting is whole, so it is kept for the next
                // press before the stop is honoured below.
                const bool finished = baked.ok() && !gpusafe::device_lost();
                if (cancel && !finished) return stop({cancelled()});
                if (!baked.ok()) {
                    // The original rows cannot ship either, so the refusal says why this bake had to run.
                    std::vector<Diagnostic> why = diagnostics_of(baked);
                    if (unfit_stock_rows) why.insert(why.begin(), *unfit_stock_rows);
                    return stop(std::move(why));
                }
                if (auto wrong = mislabelled(baked.value(), inputs.keys.lighting, min_quality, "lighting")) return stop({*wrong});
                keep(result, cache.store(baked.value()));
                if (baked.value().lightmaps) {
                    keep(result, cache.store_lightmaps(*baked.value().lightmaps));
                    baked.value().lightmaps.reset();
                }
                state.lighting = std::make_shared<const bakes::LightingArtifacts>(std::move(baked.value()));
            }
        }
    }
    if (cancel) return stop({cancelled()});

    if (bake_probes && shipped.parts.probes) {
        // Probes are captured over the lighting this state ships, so they take its quality.
        const std::vector<bakes::BakeQuality> qualities =
            state.lighting ? std::vector<bakes::BakeQuality>{state.lighting->quality} : acceptable(min_quality);
        for (bakes::BakeQuality q : qualities) {
            key_probes(inputs, q, pipeline, state.lighting.get());
            state.probes = current(snapshot.bake.probes, inputs.keys.probes, q);
            if (!state.probes) state.probes = current(cache.find_probes(inputs.keys.probes), inputs.keys.probes, q);
            if (state.probes) break;
        }
        if (!state.probes && !may_bake) {
            shipped.parts.probes = false;
            shipped.original_reflections = true;
        } else if (!state.probes) {
            const bakes::BakeQuality q = state.lighting ? state.lighting->quality : min_quality;
            key_probes(inputs, q, pipeline, state.lighting.get());
            progress.stage = kStageReflections;
            cpu_only.reset();
            Result<bakes::ProbeArtifacts> baked = pipeline.bake_probes(snapshot, inputs, state.lighting.get(), progress, cancel);
            cpu_only.emplace();
            if (cancel) return stop({cancelled()});
            if (!baked.ok()) return stop(diagnostics_of(baked));
            if (auto wrong = mislabelled(baked.value(), inputs.keys.probes, q, "reflection")) return stop({*wrong});
            keep(result, cache.store(baked.value()));
            state.probes = std::make_shared<const bakes::ProbeArtifacts>(std::move(baked.value()));
        }
    }
    // Indexed by what it was baked from, so the editor's lookup finds a Play or Export bake of this map.
    if (shipped.lighting != PlayLighting::LastBake) cache.note_baked_from(fingerprint_digest(state.covers ? *state.covers : now), state);
    if (fitted_probes && state.probes) {
        state.fitted_probes = std::move(fitted_probes);
        for (Diagnostic& d : fit_notes) result.add(std::move(d));
    }
    progress.stage = kStageDone;
    return result;
}

Result<BakeStageInput> bake_stage_input(const ExportSnapshot& snapshot, const bakes::BakeState& state,
                                        bakes::BakeParts enabled, BakePipeline& pipeline) {
    BakeStageInput in;
    in.require_fresh_lighting = enabled.lighting;
    in.require_fresh_probes = enabled.probes;
    if (enabled.lighting) in.bake.lighting = state.lighting;
    if (enabled.probes) in.bake.probes = state.probes;
    if (!enabled.lighting && !enabled.probes) return in;
    // Play and Export ship Final only; a quick preview stays in the viewport.
    if ((in.bake.lighting && in.bake.lighting->quality < bakes::BakeQuality::Final)
        || (in.bake.probes && in.bake.probes->quality < bakes::BakeQuality::Final)) {
        return Result<BakeStageInput>(std::vector<Diagnostic>{
            {Severity::Blocking, "BAKE.NOT_FINAL",
             "The export got a quick look instead of finished lighting, so nothing was written. Finish the lighting, then export again.",
             snapshot.level, {}}});
    }
    if (!snapshot.stock_fingerprints) {
        return Result<BakeStageInput>(std::vector<Diagnostic>{
            {Severity::Blocking, "BAKE.NO_STOCK",
             "The original lighting of this level has not been read yet, so the export cannot tell whether its "
             "lighting is current. Wait for the level to finish opening and try again.", snapshot.level, {}}});
    }
    in.stock = bakes::stock_state(lighting_fingerprints(snapshot), *snapshot.stock_fingerprints);
    const bool check_lighting = enabled.lighting && !in.stock.lightmap_is_stock && in.bake.lighting;
    const bool check_probes = enabled.probes && !in.stock.probes_are_stock && in.bake.probes;
    if (!check_lighting && !check_probes) return in;

    const bakes::BakeQuality first = check_lighting ? in.bake.lighting->quality : in.bake.probes->quality;
    Result<bakes::BakeInputs> gathered = pipeline.gather(snapshot, first, in.stock);
    if (!gathered.ok()) return Result<BakeStageInput>(diagnostics_of(gathered));
    bakes::BakeInputs& inputs = gathered.value();
    // A lighting part baked with the other volumes setting has another key, so it reads stale, never ships.
    inputs.bake_volumes = enabled.volumes;
    inputs.keys = {};
    if (check_probes) {
        std::vector<Diagnostic> said_by_the_bake;
        fit_empty_probes(inputs, said_by_the_bake);
    }
    if (check_lighting) {
        set_quality(inputs, in.bake.lighting->quality, pipeline);
        in.keys.lighting = inputs.keys.lighting;
    }
    if (check_probes) {
        set_quality(inputs, in.bake.probes->quality, pipeline);
        in.keys.probes = inputs.keys.probes;
    }
    return in;
}

std::string approximate_lighting_text(f32 fit_error_ev) {
    char text[80];
    std::snprintf(text, sizeof text, "Approximate lighting (fit error %.1f EV)", fit_error_ev);
    return text;
}

Result<BakeStageInput> bake_stage_input(const ExportSnapshot& snapshot, const ShippedBake& shipped,
                                        BakePipeline& pipeline) {
    Result<BakeStageInput> in = bake_stage_input(snapshot, shipped.state, shipped.parts, pipeline);
    if (in.ok() && shipped.lighting == PlayLighting::LastBake) in.value().require_fresh_lighting = false;
    if (in.ok() && shipped.lighting == PlayLighting::Simple) in.value().require_fresh_lighting = false;
    BakeStageInput* merge = in.ok() && shipped.relit && in.value().bake.lighting ? &in.value() : nullptr;
    if (merge && merge->bake.lighting->key != merge->keys.lighting) {
        // A merged bake is keyed on what it merged, not on these inputs alone: it ships only while nothing it
        // is current for reads stale, and then the freshness check takes its key (and the reflections over it).
        if (!shipped.state.covers || bakes::compare(lighting_fingerprints(snapshot), *shipped.state.covers).lighting_stale) {
            return Result<BakeStageInput>(std::vector<Diagnostic>{
                {Severity::Blocking, "BAKE.STALE",
                 "Some objects still have unfinished lighting. Open Lighting options, choose Whole map, press Finish lighting, then export again.",
                 {}, {}}});
        }
        if (merge->bake.probes) merge->keys.probes = bakes::partial_probes_key(merge->keys.probes, merge->bake.lighting->key);
        merge->keys.lighting = merge->bake.lighting->key;
    }
    return in;
}

std::optional<BakeStage> bake_stage_of(const BakeStatus& status) {
    return status.badge == LightingBadge::Baking ? status.stage : std::nullopt;
}

namespace {

// Every texel of a flat lightmap slice holds the same value, so each slice is one block repeated: one encode,
// then copies. Anything else goes to the inner encoder whole.
class RepeatedBlockEncoder final : public codecs::BcEncoder {
public:
    explicit RepeatedBlockEncoder(codecs::BcEncoder& inner) : inner_(inner) {}
    Status bc6h_uf16(std::span<const u16> rgba16f, u32 width, u32 height, codecs::BcQuality quality, std::vector<u8>& out) override {
        return repeat(rgba16f, 4, width, height, out, [&](std::span<const u16> t, u32 w, u32 h, std::vector<u8>& b) {
            return inner_.bc6h_uf16(t, w, h, quality, b);
        });
    }
    Status bc5(std::span<const u8> rg8, u32 width, u32 height, std::vector<u8>& out) override {
        return repeat(rg8, 2, width, height, out, [&](std::span<const u8> t, u32 w, u32 h, std::vector<u8>& b) { return inner_.bc5(t, w, h, b); });
    }
    Status bc4(std::span<const u8> r8, u32 width, u32 height, std::vector<u8>& out) override {
        return repeat(r8, 1, width, height, out, [&](std::span<const u8> t, u32 w, u32 h, std::vector<u8>& b) { return inner_.bc4(t, w, h, b); });
    }

private:
    template <class T, class Encode>
    static Status repeat(std::span<const T> texels, u32 channels, u32 width, u32 height, std::vector<u8>& out, Encode encode) {
        bool uniform = texels.size() >= channels && texels.size() == u64{width} * height * channels;
        for (u64 i = channels; uniform && i < texels.size(); ++i) uniform = texels[i] == texels[i % channels];
        if (!uniform) return encode(texels, width, height, out);
        std::vector<T> block(16u * channels);
        for (u64 i = 0; i < block.size(); ++i) block[i] = texels[i % channels];
        std::vector<u8> one;
        if (Status s = encode(std::span<const T>(block), 4u, 4u, one); !s.ok()) return s;
        const u64 blocks = u64{width / 4} * (height / 4);
        out.resize(one.size() * blocks);
        for (u64 b = 0; b < blocks; ++b) std::copy(one.begin(), one.end(), out.begin() + static_cast<std::ptrdiff_t>(b * one.size()));
        return {};
    }
    codecs::BcEncoder& inner_;
};

u8 unorm8_of(f32 v) { return static_cast<u8>(std::lround(std::clamp(v, 0.f, 1.f) * 255.f)); }

std::string without_end_stop(std::string text) {
    while (!text.empty() && (text.back() == '.' || text.back() == ' ')) text.pop_back();
    return text;
}

}  // namespace

Result<bakes::LightingArtifacts> flat_sky_lighting(const bakes::BakeInputs& inputs) {
    using R = Result<bakes::LightingArtifacts>;
    constexpr u64 kSetTexels = u64{1024} * 1024;   // encode_lighting's set
    constexpr f32 kPi = 3.14159265f;
    // About half the global law's sky (ambient_radiance ~0.02), x pi: dim, but every surface still reads.
    constexpr f32 kDarkestIrradiance = 0.01f * kPi;
    Result<bakes::ChartPlan> plan = bakes::plan_charts(inputs);
    if (!plan.ok()) return R(diagnostics_of(plan));
    const bakes::ChartPlan& charts = plan.value();

    const bakes::LightAssignment& law = inputs.assignment;
    const bool sky = law.ambient != bakes::AmbientModel::None;
    const f32 radiance[3] = {sky ? law.ambient_radiance.r : 0.f, sky ? law.ambient_radiance.g : 0.f, sky ? law.ambient_radiance.b : 0.f};
    bakes::IrradianceSamples samples{};
    for (int c = 0; c < 3; ++c) {
        // An open uniform sky gives pi x its radiance on any normal.
        const f32 e = std::max(kPi * radiance[c], kDarkestIrradiance);
        for (u32 j = 0; j < bakes::kFitNormals; ++j) samples.e[j][c] = e;
    }
    f32 four[4][3];
    bakes::gi4_to_slices(bakes::fit_gi4(samples, {0.f, 0.f, 1.f}), four);
    const bakes::Texel5 five = bakes::fit_gi5(samples);

    bakes::RawLighting raw;
    // Keyed apart from the real bake of these inputs, so it never stands in for one.
    raw.key = inputs.keys.lighting;
    raw.key[0] ^= 0xF1;
    raw.set_count = charts.set_count;
    raw.set_slices = charts.set_slices;
    raw.slices_per_set = charts.level_slices;
    for (const u8 k : charts.set_slices) raw.slices_per_set = std::max<u32>(raw.slices_per_set, k);
    const u64 sets = raw.set_count;
    raw.gi.assign(sets * raw.slices_per_set * kSetTexels * 4, 0);
    for (u64 set = 0; set < sets; ++set) {
        const u32 k = raw.set_slices.empty() ? raw.slices_per_set : raw.set_slices[set];
        for (u32 slice = 0; slice < k; ++slice) {
            const f32* v = k == 5 ? five.tap[slice] : four[slice];
            const u16 texel[4] = {codecs::float_to_half(v[0]), codecs::float_to_half(v[1]), codecs::float_to_half(v[2]),
                                  codecs::float_to_half(1.f)};
            u16* plane = raw.gi.data() + (set * raw.slices_per_set + slice) * kSetTexels * 4;
            for (u64 t = 0; t < kSetTexels; ++t) std::copy(texel, texel + 4, plane + t * 4);
        }
    }
    // Fully open: no occlusion of the ambient specular, no shadow on the sun or the masked lights.
    const bakes::AoTexel open = bakes::fit_ao(1.f, {0.f, 0.f, 0.f});
    raw.ao0.resize(sets * kSetTexels * 2);
    raw.ao1.resize(sets * kSetTexels * 2);
    for (u64 t = 0; t < sets * kSetTexels; ++t) {
        raw.ao0[t * 2] = unorm8_of(open.ao0[0]);
        raw.ao0[t * 2 + 1] = unorm8_of(open.ao0[1]);
        raw.ao1[t * 2] = unorm8_of(open.ao1[0]);
        raw.ao1[t * 2 + 1] = unorm8_of(open.ao1[1]);
    }
    raw.dir_occ.assign(sets * kSetTexels, 255);
    raw.pun_occ.assign(sets * kSetTexels, 255);

    const std::unique_ptr<codecs::BcEncoder> cpu = codecs::make_cpu_bc_encoder();
    RepeatedBlockEncoder encoder(*cpu);
    Result<bakes::LightingArtifacts> encoded = bakes::encode_lighting(raw, {}, inputs, charts, encoder);
    if (encoded.ok()) {
        for (Diagnostic& d : bakes::unbaked_in_game_warnings(inputs, charts)) encoded.value().report.warnings.push_back(std::move(d));
    }
    return encoded;
}

bool bake_refusal_has_fallback(std::span<const Diagnostic> why) {
    return !why.empty() && std::none_of(why.begin(), why.end(), [](const Diagnostic& d) {
        return d.code == "BAKE.CANCELLED" || d.code == "BAKE.NO_STOCK" || d.code == "BAKE.GPU_RESET" || d.code.starts_with("QUEST.");
    });
}

std::string fallback_cause(std::span<const Diagnostic> why) {
    for (const Diagnostic& d : why) {
        if (d.code == "BAKE.NO_DXR" || d.message.find("no ray-tracing GPU") != std::string::npos) return std::string(kNoRayTracingCause);
    }
    for (const Diagnostic& d : why) {
        if (d.severity == Severity::Blocking && !d.message.empty()) return without_end_stop(d.message);
    }
    return "the lighting could not be finished";
}

std::string fallback_lighting_text(const ShippedBake& shipped, std::string_view cause) {
    const std::string because = "the lighting could not be finished (" + std::string(cause) + ")";
    const std::string again = std::string(" It plays and exports normally. Press Finish lighting to light it fully")
                              + (cause == kNoRayTracingCause ? " on a PC with a ray-tracing GPU." : ".");
    switch (shipped.lighting) {
    case PlayLighting::Simple:
        return "Simple lighting: " + because + ", and a blank map has no original lighting to keep, so it ships flat sky "
               "light with no finished shadows or bounced light." + again;
    case PlayLighting::LastBake:
        return "Last finished lighting used: " + because + ", so the map uses its last finished lighting (" + std::to_string(shipped.edits_since)
               + (shipped.edits_since == 1 ? " edit" : " edits") + " since); objects added since have no finished lighting." + again;
    case PlayLighting::Current:
        if (shipped.parts.lighting) return "Earlier lighting used: " + because + ", so the map uses earlier lighting that still fits it." + again;
        break;
    default:
        break;
    }
    return "Original lighting: " + because + ", so the map ships the level's original lighting; moved, edited and new "
           "objects are not relit." + again;
}

Result<ShippedBake> fallback_lighting_for_ship(const ExportSnapshot& snapshot, bakes::BakeParts enabled, BakeCache* cache,
                                               BakePipeline& pipeline, const std::atomic<bool>& cancel) {
    using R = Result<ShippedBake>;
    if (!codecs::stock_world_removed(snapshot.document)) {
        if (cache != nullptr && snapshot.stock_fingerprints) {
            render::BakeProgress progress;
            R kept = bake_for_ship(snapshot, bakes::BakeQuality::Final, false, enabled, *cache, progress, cancel, pipeline);
            if (kept.ok() || cancel) return kept;
        }
        return R{ShippedBake{{}, {}, PlayLighting::Original}};
    }
    if (!snapshot.stock_fingerprints) {
        return R(std::vector<Diagnostic>{{Severity::Blocking, "BAKE.NO_STOCK",
                                          "The original lighting of this level has not been read yet. Wait for the level to "
                                          "finish opening and try again.", snapshot.level, {}}});
    }
    const bakes::StockState stock = bakes::stock_state(lighting_fingerprints(snapshot), *snapshot.stock_fingerprints);
    Result<bakes::BakeInputs> gathered = pipeline.gather(snapshot, bakes::BakeQuality::Final, stock);
    if (!gathered.ok()) return R(diagnostics_of(gathered));
    if (cancel) return R(std::vector<Diagnostic>{cancelled()});
    Result<bakes::LightingArtifacts> flat = flat_sky_lighting(gathered.value());
    if (!flat.ok()) return R(diagnostics_of(flat));
    ShippedBake shipped{{}, {}, PlayLighting::Simple};
    shipped.parts.lighting = true;
    shipped.state.lighting = std::make_shared<const bakes::LightingArtifacts>(std::move(flat.value()));
    return R{std::move(shipped)};
}

std::string nothing_new_reason(const bakes::StaleSummary& stale) {
    if (stale.added_instances > 0) return {};
    const std::string settings = stale.settings_changed
                                     ? " Lighting settings changed: press Finish lighting to update everything."
                                     : "";
    const std::size_t stale_count = stale.hatch.size();
    if (stale_count == 0) return "No new objects to light, and nothing is out of date." + settings;
    return "No new objects to light: every object already has lighting. " + std::to_string(stale_count)
         + (stale_count == 1 ? " object is" : " objects are")
         + " out of date (hatched yellow): choose Only objects that changed to light "
         + (stale_count == 1 ? "it." : "them.") + settings;
}

bakes::StaleSummary shipped_staleness(const bakes::LightingFingerprints& now, const bakes::LightingFingerprints& stock,
                                      const std::optional<bakes::LightingFingerprints>& bound_from, const bakes::BakeState& bound,
                                      std::span<const bakes::InstanceBakeState> surfaces) {
    const bakes::StockState st = bakes::stock_state(now, stock);
    bakes::StaleSummary stale = bakes::compare(now, bound_from ? *bound_from : stock);
    if (bound_from && (!bound.lighting || !bound.probes)) {
        bakes::StaleSummary vs_stock = bakes::compare(now, stock);
        if (!bound.lighting) {
            stale.lighting_stale = vs_stock.lighting_stale;
            stale.changed_instances = vs_stock.changed_instances;
            stale.added_instances = vs_stock.added_instances;
            stale.lights_changed = vs_stock.lights_changed;
            stale.materials_changed = vs_stock.materials_changed;
            stale.layers_changed = vs_stock.layers_changed;
            stale.settings_changed = vs_stock.settings_changed;
            stale.hatch = std::move(vs_stock.hatch);
        }
        if (!bound.probes) {
            stale.probes_stale = vs_stock.probes_stale;
            stale.look_changed = vs_stock.look_changed;
        }
    }
    // Export keys a bake on kBakerVersion and the baker build, so it rebakes these whatever the fingerprints say.
    const auto by_another_baker = [](const auto& part) {
        return part.baker_version != bakes::kBakerVersion || part.baker_build != bakes::baker_build_fingerprint();
    };
    const bool lighting_outdated = bound.lighting && by_another_baker(*bound.lighting);
    const bool probes_outdated = bound.probes && by_another_baker(*bound.probes);
    stale.baker_changed = lighting_outdated || probes_outdated;
    stale.lighting_stale = stale.lighting_stale || lighting_outdated;
    stale.hatch = bakes::out_of_date_actors(surfaces);
    stale.probes_stale = stale.probes_stale || stale.baker_changed;
    if (st.lightmap_is_stock) {
        stale.lighting_stale = false;
        stale.changed_instances = 0;
        stale.added_instances = 0;
        stale.lights_changed = false;
        stale.materials_changed = false;
        stale.layers_changed = false;
        stale.settings_changed = false;
        stale.hatch.clear();
    }
    if (st.probes_are_stock) {
        stale.probes_stale = false;
        stale.look_changed = false;
    }
    if (stock.lightmap_empty && !bound.lighting && !now.instances.empty()) {
        stale.never_baked = true;
        stale.lighting_stale = true;
    }
    return stale;
}

bakes::StaleSummary shipped_staleness(const bakes::LightingFingerprints& now, const bakes::LightingFingerprints& stock,
                                      const std::optional<bakes::LightingFingerprints>& bound_from, const bakes::BakeState& bound) {
    return shipped_staleness(now, stock, bound_from, bound, surface_states_of(now, stock, bound_from, bound));
}

std::vector<bakes::InstanceBakeState> surface_states_of(const bakes::LightingFingerprints& now,
                                                        const bakes::LightingFingerprints& stock,
                                                        const std::optional<bakes::LightingFingerprints>& bound_from,
                                                        const bakes::BakeState& bound,
                                                        std::span<const bakes::NodeBounds> bounds) {
    const bool against_bake = bound_from && bound.lighting;
    std::vector<bakes::InstanceBakeState> states = bakes::surface_states(now, against_bake ? *bound_from : stock, bounds);
    const bool stock_ships = bakes::stock_state(now, stock).lightmap_is_stock;
    const bool other_baker = against_bake && (bound.lighting->baker_version != bakes::kBakerVersion
                                              || bound.lighting->baker_build != bakes::baker_build_fingerprint());
    if (stock_ships || other_baker) {
        for (bakes::InstanceBakeState& s : states) s.state = stock_ships ? bakes::SurfaceState::Current : bakes::SurfaceState::NeedsBake;
    }
    return states;
}

bakes::SurfaceState surface_state(const BakeStatus& status, ActorId actor) {
    const auto at = std::lower_bound(status.surfaces.begin(), status.surfaces.end(), actor,
                                     [](const bakes::InstanceBakeState& s, ActorId id) { return s.actor < id; });
    return at != status.surfaces.end() && at->actor == actor ? at->state : bakes::SurfaceState::Current;
}

std::string_view surface_state_text(bakes::SurfaceState state) {
    switch (state) {
    case bakes::SurfaceState::NeedsBake:     return "Lighting not finished (added, moved or edited)";
    case bakes::SurfaceState::MayBeOutdated: return "Lighting: may be out of date (something near it, or a light, changed)";
    case bakes::SurfaceState::Current:       break;
    }
    return {};
}

model::BakeDelta bake_delta_of(const BakeStatus& status, bakes::BakeParts enabled) {
    model::BakeDelta delta;
    delta.lighting_bakes = enabled.lighting;   // known before the verdict: the badge offers Bake from the same parts
    delta.probes_bakes = enabled.probes;
    if (!status.checked) return delta;
    delta.known = true;
    delta.lighting_stale = status.stale.lighting_stale;
    delta.probes_stale = status.stale.probes_stale;
    delta.changed = status.stale.hatch;
    return delta;
}

BakeStatus stale_status(const bakes::StaleSummary& stale, bakes::BakeParts enabled, const bakes::BakeState& bound,
                        std::string_view unsupported, bool custom_map) {
    BakeStatus status;
    status.stale = stale;
    status.checked = true;
    status.custom_map = custom_map;
    if (stale.lighting_stale) {
        status.badge = LightingBadge::Stale;
        status.can_bake = enabled.lighting;
        if (enabled.lighting && (custom_map || stale.never_baked) && !bound.lighting) {
            status.text = kNotBakedText;
        } else if (enabled.lighting && edit_count(stale) == 0 && stale.baker_changed) {
            status.text = "Lighting out of date - made by another editor version - Finish lighting";
        } else if (enabled.lighting && stale.settings_changed) {
            status.text = kSettingsChangedText;
        } else if (enabled.lighting) {
            const u32 changes = edit_count(stale);
            status.text = "Lighting out of date - " + std::to_string(changes) + (changes == 1 ? " change" : " changes")
                          + " - Finish lighting";
        } else if (!unsupported.empty()) {
            status.text = unsupported_level_text(unsupported);
        } else {
            status.text = "Lighting can't be redone yet - this export uses the original level's lighting and "
                          "reflections";
        }
    } else if (stale.probes_stale && !(bound.lighting && !bound.probes && !enabled.probes)) {
        // A lighting bake with reflections off leaves them stock by design; the parts row says so.
        status.badge = LightingBadge::ReflectionsStale;
        status.can_bake = enabled.probes;
        status.text = enabled.probes     ? "Reflections out of date - Finish lighting"
                      : enabled.lighting ? kReflectionsOriginalText
                                         : "Reflections can't be redone yet - this export uses the original "
                                           "level's reflections";
    } else if (!bound.lighting && !bound.probes) {
        status.badge = LightingBadge::Stock;
        status.text = custom_map ? kNotBakedText : kStockLightingText;
    } else if (bake_charted_nothing(bound)) {
        status.badge = custom_map ? LightingBadge::CustomMap : LightingBadge::Current;
        status.text = kNothingToBakeText;
    } else if (bound.lighting && bound.lighting->calibration == bakes::CalibrationStatus::Uncalibrated && !custom_map) {
        status.badge = LightingBadge::Uncalibrated;
        status.text = "Lighting uncalibrated for this level";
    } else if (bound.lighting && bound.lighting->calibration == bakes::CalibrationStatus::Approximate) {
        status.badge = LightingBadge::Approximate;
        status.text = approximate_lighting_text(bound.lighting->fit_error_ev);
    } else if (bakes::effective_quality(bound) < bakes::BakeQuality::Final) {
        status.badge = LightingBadge::PreviewQuality;
        status.can_bake = enabled.lighting || enabled.probes;
        status.text = kQuickPreviewText;
    } else if (custom_map && bound.lighting) {
        status.badge = LightingBadge::CustomMap;
        status.text = kCustomMapLightingText;
    } else {
        status.badge = LightingBadge::Current;
        status.text = "Lighting up to date";
    }
    return status;
}

namespace {

constexpr std::chrono::milliseconds kStageWatchPoll{250};

std::string stage_words(u32 stage) {
    std::string words = kBakeStageNames[std::min<u32>(stage, kStageDone)];
    words[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(words[0])));
    return words;
}

Diagnostic gpu_stalled(u32 stage) {
    return {Severity::Blocking, "BAKE.GPU_STALLED",
            "The GPU stopped responding during " + stage_words(stage) + ". Your map is safe; try again or choose a lower quality in Lighting options.",
            {}, {}};
}

Diagnostic gpu_reset(u32 stage) {
    return {Severity::Blocking, "BAKE.GPU_RESET",
            "The GPU was reset during " + stage_words(stage)
                + ". Your map is safe; the editor starts the graphics card again and offers to try once more.",
            {}, {}};
}

Diagnostic gpu_reset_earlier() {
    return {Severity::Blocking, "BAKE.GPU_RESET",
            "The graphics card was reset, so the lighting can't be finished now. Your map is safe; restart the editor, then try again.",
            {}, {}};
}

// A refusal the status line can show: a failed bake always leads with a Blocking sentence.
Result<bakes::BakeState> explained(Result<bakes::BakeState> baked, u32 stage) {
    if (baked.ok()) return baked;
    for (const Diagnostic& d : baked.diagnostics())
        if (d.severity == Severity::Blocking && !d.message.empty()) return baked;
    std::vector<Diagnostic> diagnostics = diagnostics_of(baked);
    diagnostics.insert(diagnostics.begin(),
                       Diagnostic{Severity::Blocking, "BAKE.FAILED",
                        "The lighting stopped during " + stage_words(stage)
                            + " without giving a reason. Your map is unchanged; try again, or choose a lower quality in Lighting options. Last step: "
                            + gpusafe::progress_text(),
                        {}, {}});
    return refused(std::move(diagnostics));
}

using ProgressSample = std::array<u64, 10>;

ProgressSample progress_sample(const render::BakeProgress& p) {
    const gpusafe::Progress& g = gpusafe::progress();
    return {p.stage.load(), p.done.load(), p.total.load(), reinterpret_cast<std::uintptr_t>(g.phase.load()), g.step.load(),
            g.steps.load(), g.fence_completed.load(), g.pso_finished.load(), g.submits.load(), g.work_done.load()};
}

}  // namespace

struct StageWatch::State {
    const render::BakeProgress&            progress;
    std::atomic<bool>&                     cancel;
    StageWatchLimits                       limits;
    std::function<void(const Diagnostic&)> on_stop;
    mutable std::mutex                     mutex;
    std::condition_variable                wake;
    bool                                   done = false;
    std::optional<Diagnostic>              stopped;
    std::thread                            thread;
};

StageWatch::StageWatch(const render::BakeProgress& progress, std::atomic<bool>& cancel, StageWatchLimits limits,
                       std::function<void(const Diagnostic&)> on_stop)
    : state_(new State{progress, cancel, limits, std::move(on_stop)}) {
    state_->thread = std::thread([&s = *state_] {
        ProgressSample last = progress_sample(s.progress);
        auto           moved = std::chrono::steady_clock::now();
        std::unique_lock lock(s.mutex);
        while (!s.wake.wait_for(lock, kStageWatchPoll, [&s] { return s.done; })) {
            const u32  stage = std::min<u32>(s.progress.stage.load(), kStageDone - 1);
            const bool lost = gpusafe::device_lost();
            if (!lost) {
                const ProgressSample now = progress_sample(s.progress);
                const std::chrono::milliseconds limit = s.limits.per_stage[stage];
                const bool cpu_step_open = gpusafe::progress().cpu_running.load() > 0;
                if (now != last || cpu_step_open || limit <= std::chrono::milliseconds::zero()) {
                    last = now;
                    moved = std::chrono::steady_clock::now();
                    continue;
                }
                if (std::chrono::steady_clock::now() - moved < limit) continue;
            }
            s.stopped = lost ? gpu_reset(stage) : gpu_stalled(stage);
            s.cancel = true;
            render::log_bake_line(s.stopped->code + ": " + s.stopped->message + " Last step: " + gpusafe::progress_text());
            if (s.on_stop) s.on_stop(*s.stopped);
            return;
        }
    });
}

StageWatch::~StageWatch() {
    {
        std::lock_guard lock(state_->mutex);
        state_->done = true;
    }
    state_->wake.notify_all();
    state_->thread.join();
}

std::optional<Diagnostic> StageWatch::stopped() const {
    std::lock_guard lock(state_->mutex);
    return state_->stopped;
}

struct BakeJob::State {
    render::BakeProgress progress;
    std::atomic<bool> cancel{false};
    std::atomic<bool> finished{false};
    std::atomic<bool> waiting_for_gpu{false};   // another process holds the machine-wide GPU lock
    std::string       gpu_holder;               // who, while waiting_for_gpu; guarded by stop_mutex
    std::mutex        stop_mutex;
    std::string       stop_text;                // the stage watch's sentence once it cancelled the bake
    std::optional<Result<bakes::BakeState>> result;   // written before `finished`, read after it
    bool taken{false};
    std::chrono::steady_clock::time_point started{std::chrono::steady_clock::now()};
    double seconds{};
    std::thread worker;
    std::function<void(const Result<bakes::BakeState>&)> write_log;   // set before `finished`
    bool log_closed{false};                                           // UI thread

    // The result's text reaches the bake log only once its names are filled (FWR-134).
    void close_log() {
        if (log_closed || !result || !write_log) return;
        log_closed = true;
        write_log(*result);
    }
};

BakeJob::BakeJob(ExportSnapshot snapshot, BakeRequest request, std::shared_ptr<BakeCache> cache)
    : BakeJob(std::move(snapshot), request, std::move(cache), editor_bake_pipeline(), bakes::kShippedBakeParts) {}

BakeJob::BakeJob(ExportSnapshot snapshot, BakeRequest request, std::shared_ptr<BakeCache> cache,
                 std::shared_ptr<BakePipeline> pipeline, bakes::BakeParts enabled)
    : state_(std::make_shared<State>()) {
    state_->worker = std::thread([state = state_.get(), snapshot = std::move(snapshot), request, cache = std::move(cache),
                                  pipeline = std::move(pipeline), enabled]() mutable {
        foundation::ScopedIdNamer names(snapshot_id_names(snapshot.document, snapshot.names),
                                        game_name_source(std::make_shared<const NameTable>(snapshot.names)));
        render::open_bake_log();
        // The GPU hold ends before the job reports finished, so the frames that reap it are not paced as a bake's.
        Result<bakes::BakeState> result = [&]() -> Result<bakes::BakeState> {
            try {
                // Before the GPU hold: the encode is CPU work, and a GPU encoder must not queue behind this bake.
                if (Status textures = wait_for_quest_textures(snapshot, state->progress, state->cancel); !textures.ok())
                    return refused(std::vector<Diagnostic>(textures.diagnostics().begin(), textures.diagnostics().end()));
                const gpusafe::HeavyGpuJob gpu_job("bake", true, &state->cancel, [state] {
                    const std::string who = gpusafe::machine_lock_holders_text();
                    {
                        std::lock_guard lock(state->stop_mutex);
                        state->gpu_holder = who;
                    }
                    state->waiting_for_gpu = true;
                    render::log_bake_line("waiting for the GPU: " + who + " holds the machine-wide GPU lock");
                });
                state->waiting_for_gpu = false;
                if (const std::string failure = gpusafe::MachineLock::instance().failure(); !failure.empty()) {
                    render::log_bake_line(failure);
                }
                if (gpu_job.drain_timed_out()) {
                    render::log_bake_line("a Content preview was still drawing after "
                                          + std::to_string(gpusafe::kYieldingDrainLimit.count()) + " ms; the bake starts anyway");
                }
                const StageWatch watch(state->progress, state->cancel, request.watchdog, [state](const Diagnostic& d) {
                    std::lock_guard lock(state->stop_mutex);
                    state->stop_text = d.message;
                });
                const bool lost_before = gpusafe::device_lost();
                const Result<bakes::BakeParts> parts = bake_parts_for(snapshot, enabled, *pipeline);
                Result<bakes::BakeState> baked =
                    lost_before ? refused({gpu_reset_earlier()})
                    : !gpu_job.held() ? refused({ui::cancelled()})
                    : !parts.ok() ? refused(diagnostics_of(parts))
                    : machine_refused(parts) ? refused({{Severity::Blocking, "BAKE.NO_DXR", no_dxr_bake_text(), {}, {}}})
                    : cache     ? ensure_bake(snapshot, request.quality, parts.value(), *cache, state->progress, state->cancel, *pipeline, request.scope)
                                : refused({{Severity::Blocking, "BAKE.FAILED", "There is no folder to keep the finished lighting in.", {}, {}}});
                if (const std::optional<Diagnostic> stopped = watch.stopped()) {
                    baked = refused({*stopped});
                } else if (!baked.ok() && !lost_before && gpusafe::device_lost()) {
                    // The pass that met the removed device reports its own HRESULT; the owner needs the cause.
                    baked = refused({gpu_reset(state->progress.stage.load())});
                }
                // Freed here rather than when the thread object goes: take_result joins on the UI thread.
                snapshot = ExportSnapshot{};
                pipeline.reset();
                cache.reset();
                return explained(std::move(baked), state->progress.stage.load());
            } catch (...) {
                // The GPU hold and the stage watch have unwound; the editor keeps running and the bound state is kept.
                Result<bakes::BakeState> failed = refused({job_failure("The bake", "BAKE.FAILED")});
                snapshot = ExportSnapshot{};
                pipeline.reset();
                cache.reset();
                return failed;
            }
        }();
        state->seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - state->started).count();
        // Runs on the UI thread after fill_names; the bake zone is additions-only, so the base lines stay as they were.
        state->write_log = [state](const Result<bakes::BakeState>& result) {
        for (const Diagnostic& d : result.diagnostics()) render::log_bake_line(d.code + ": " + d.message);
        render::log_bake_line("bake finished in " + std::to_string(state->seconds) + " s");
        render::close_bake_log();
        };
        state->result = std::move(result);
        state->finished.store(true, std::memory_order_release);
    });
}

BakeJob::~BakeJob() {
    if (!state_) return;
    state_->cancel = true;
    if (state_->worker.joinable()) state_->worker.join();
    if (state_->result && !state_->taken) foundation::fill_names(*state_->result);
    state_->close_log();
}

BakeJob::Poll BakeJob::poll() {
    Poll p;
    const u32 stage = state_->progress.stage.load();
    const u32 done = state_->progress.done.load(), total = state_->progress.total.load();
    p.stage = stage;
    p.fraction = total ? std::min(1.f, static_cast<f32>(done) / static_cast<f32>(total)) : 0.f;
    if (this->done()) {
        p.fraction = 1.f;
        if (state_->result && !state_->taken) {
            foundation::fill_names(*state_->result);
            state_->close_log();
            for (const Diagnostic& d : state_->result->diagnostics()) p.issues.push_back({d.severity, d.code, d.message, {}});
        }
        p.stage = kStageDone;
        char text[48];
        std::snprintf(text, sizeof text, "Done in %.0f s", state_->seconds);
        p.text = text;
        return p;
    }
    {
        std::lock_guard lock(state_->stop_mutex);
        if (!state_->stop_text.empty()) {
            p.stage = kNoStage;
            p.text = state_->stop_text;
            return p;
        }
    }
    if (state_->waiting_for_gpu) {
        std::lock_guard lock(state_->stop_mutex);
        p.stage = kNoStage;
        p.text = "Waiting for the GPU: " + state_->gpu_holder + " is using it...";
        return p;
    }
    p.text = stage < std::size(kBakeStageNames) ? kBakeStageNames[stage] : "Finishing";
    if (total) p.text += " " + std::to_string(static_cast<u32>(p.fraction * 100.f)) + " %";
    if (const u32 mode = state_->progress.mode.load()) p.text += std::string(" - ") + render::bake_mode_status(mode);
    return p;
}

void BakeJob::cancel() { state_->cancel = true; }

bool BakeJob::cancelled() const { return state_->cancel; }

bool BakeJob::done() const { return state_->finished.load(std::memory_order_acquire); }

std::optional<Result<bakes::BakeState>> BakeJob::take_result() {
    if (!done() || state_->taken) return std::nullopt;
    state_->taken = true;
    if (state_->worker.joinable()) state_->worker.join();
    if (state_->result) foundation::fill_names(*state_->result);
    state_->close_log();
    return std::move(state_->result);
}

}  // namespace echo::ui

#include <ui/probe_bake.hpp>

#include <algorithm>
#include <echo/renderer/bake.hpp>
#include <iterator>
#include <cstdio>
#include <array>
#include <chrono>
#include <mutex>
#include <string>
#include <utility>

#include <echo/bakes/bake.hpp>
#include <echo/bakes/bake_inputs.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/foundation/gpu_guard.hpp>
#include <echo/renderer/camera.hpp>
#include <echo/renderer/lightmap_scene.hpp>
#include <echo/renderer/material_scene.hpp>
#include <echo/renderer/mesh_scene.hpp>
#include <echo/renderer/scene.hpp>
#include <echo/renderer/canvas_raster.hpp>
#include <ui/canvas_set.hpp>
#include <ui/game_names.hpp>
#include <ui/id_name_snapshot.hpp>
#include <ui/mesh_source.hpp>
#include <ui/state_lighting.hpp>

namespace echo::ui {

namespace {

template <class T>
std::vector<Diagnostic> diagnostics_of(const Result<T>& r) {
    return {r.diagnostics().begin(), r.diagnostics().end()};
}
std::vector<Diagnostic> diagnostics_of(const Status& s) { return {s.diagnostics().begin(), s.diagnostics().end()}; }

// The state's baked light map and pages first, the level's stock files for everything else (instance
// rows and pool are the bake's, bound to the Document as the viewport binds them; volumes stay stock).
class BakedLightmapProvider final : public render::LightmapProvider {
public:
    BakedLightmapProvider(const bakes::LightingArtifacts& lighting, std::filesystem::path corpus, std::string level)
        : lighting_(lighting), stock_(corpus, level),
          // Non-owning, like lighting_: the caller keeps the artifacts alive for the preview's life.
          bound_(state_lightmap_provider(std::shared_ptr<const bakes::LightingArtifacts>(std::shared_ptr<const bakes::LightingArtifacts>{}, &lighting),
                                         nullptr, std::move(corpus), std::move(level))) {}
    bool fetch_static_instances(std::vector<u8>& out) override { return stock_.fetch_static_instances(out); }
    bool fetch_light_uv_pool(std::vector<u8>& out) override { return stock_.fetch_light_uv_pool(out); }
    bool fetch_scene(std::vector<u8>& out) override { return stock_.fetch_scene(out); }
    void fetch_companion_scenes(std::vector<std::vector<u8>>& out) override { stock_.fetch_companion_scenes(out); }
    bool fetch_decals(std::vector<u8>& out) override { return stock_.fetch_decals(out); }
    bool fetch_light_maps(std::vector<u8>& out) override {
        for (const bakes::ArtifactFile& f : lighting_.files) {
            if (f.role != bakes::ArtifactRole::LightMapResource) continue;
            out = f.bytes;
            return true;
        }
        return stock_.fetch_light_maps(out);
    }
    bool fetch_texture(Symbol64 asset, render::TextureBlobs& out) override {
        const bakes::ArtifactFile* resource = nullptr;
        const bakes::ArtifactFile* gpu = nullptr;
        for (const bakes::ArtifactFile& f : lighting_.files) {
            if (f.name != asset) continue;
            if (f.type_name == "cgtextureresourceWin10") resource = &f;
            if (f.type_name == "cgtextureresourceWin10gpu") gpu = &f;
        }
        if (resource == nullptr || gpu == nullptr) return stock_.fetch_texture(asset, out);
        out.resource = resource->bytes;
        out.sidecar = gpu->bytes;
        return true;
    }

    // The bake's own static-instance rows and LIGHTUV pool, as the viewport binds them: the baked pages
    // drawn through the Document's rows leave a new chart (a blank map's room) a stand-in, captured black.
    bool fetch_bound_tables(const model::Document& doc, std::vector<u8>& table, std::vector<u8>& pool) override {
        return bound_->fetch_bound_tables(doc, table, pool);
    }
    std::string bound_tables_refusal() const override { return bound_->bound_tables_refusal(); }

private:
    const bakes::LightingArtifacts&           lighting_;
    CorpusLightmapProvider                    stock_;
    std::shared_ptr<render::LightmapProvider> bound_;
};

// probe_crash_tests' must-fails (--mutant): ECHO_PROBECRASH_MUTANT names the fix to skip.
static bool probecrash_mutant(const char* name) {
    char*       value = nullptr;
    std::size_t size = 0;
    const bool  on = _dupenv_s(&value, &size, "ECHO_PROBECRASH_MUTANT") == 0 && value != nullptr && std::strcmp(value, name) == 0;
    std::free(value);
    return on;
}

Diagnostic cancelled() { return {Severity::Blocking, "BAKE.CANCELLED", "The bake was cancelled.", {}, {}}; }

// The level's canvases bound as the viewport binds them (ui::bind_level_canvases), then rendered before the
// residency settles: the raster renders no canvas while probe faces or settle frames are in flight
// (FrameCtx::exclusive_jobs), and a receiver whose canvas has no RT yet draws its own placeholder texture.
Status show_level_canvases(CapturePreview& preview, const ExportSnapshot& snapshot) {
    render::PreviewRenderer& renderer = *preview.renderer;
    render::CanvasRaster*    raster = render::canvas_raster_of(renderer);
    if (raster == nullptr) return {};   // not the D3D12 preview
    gpusafe::set_phase("open: canvases");
    preview.canvases = gpusafe::cpu_step([&] { return std::make_unique<CanvasCorpus>(snapshot.corpus); });
    raster->set_sources(preview.canvases->sources());
    const LaunchNames names = [&snapshot] {
        return foundation::IdNamerSources{snapshot_id_names(snapshot.document, snapshot.names),
                                          game_name_source(std::make_shared<const NameTable>(snapshot.names))};
    };
    const LevelCanvases bound = bind_level_canvases(renderer, snapshot.document, *preview.canvases, names);
    if (!bound.status.ok()) return bound.status;
    // Two canvases render per frame (render::kCanvasesPerFrame); a raster that stops making progress is reported.
    constexpr int kStallFrames = 8;
    int           frames = 0, stalled = 0;
    u64           rendered = raster->stats().canvases_rendered;
    while (raster->work_queued() && stalled < kStallFrames) {
        gpusafe::set_phase("open: canvas frame", static_cast<unsigned>(frames) + 1);
        Result<render::CapturedHdrFrame> frame = renderer.capture_with_source(render::FlyCamera{}, 64, 64);
        if (!frame.ok()) return Status(diagnostics_of(frame));
        ++frames;
        stalled = raster->stats().canvases_rendered == rendered ? stalled + 1 : 0;
        rendered = raster->stats().canvases_rendered;
    }
    std::size_t receivers = 0, world = 0;
    for (const render::CanvasDraw& d : bound.set->draws) {
        receivers += d.mode == render::CanvasDrawMode::Override && !d.placements.empty();
        world += d.mode == render::CanvasDrawMode::Free && d.placement == render::CanvasDrawPlacement::World;
    }
    render::probe_bake_log("probe-capture: " + std::to_string(bound.set->canvases.size()) + " canvases bound (" + std::to_string(receivers)
                           + " receiver rows, in probe faces only with ProbeContent::canvas_receivers, " + std::to_string(world) + " free World rows the preview does not draw), "
                           + std::to_string(raster->stats().canvases_rendered) + " rendered in " + std::to_string(frames) + " frames"
                           + (raster->work_queued() ? "; the raster stalled with canvases left, their receivers draw their own texture" : ""));
    return {};
}

}  // namespace

CapturePreview::~CapturePreview() = default;

Result<std::unique_ptr<CapturePreview>> open_capture_preview(const ExportSnapshot& snapshot,
                                                             const bakes::LightingArtifacts* lighting) {
    using R = Result<std::unique_ptr<CapturePreview>>;
    render::PreviewOptions options;
    options.clear_colour = {0.f, 0.f, 0.f, 0.f};
    gpusafe::set_phase("open: device");
    Result<render::PreviewPtr> created = render::PreviewRenderer::create(options);
    if (!created.ok()) return R(diagnostics_of(created));
    auto preview = std::make_unique<CapturePreview>();
    preview->renderer = std::move(created.value());
    render::PreviewRenderer& renderer = *preview->renderer;
    const model::Document& doc = snapshot.document;
    // Reading and building the scene is processor work; only the renderer's own calls may wait for the card.
    std::optional<gpusafe::CpuStepScope> cpu_only(std::in_place);
    preview->assets = std::make_unique<ViewportAssets>(
        snapshot.corpus, snapshot.level,
        [&doc](std::vector<u8>& bytes) { return importers::document_static_instances(doc, bytes); }, &doc);
    auto scene = render::build_scene(doc, 1);
    cpu_only.reset();
    renderer.set_asset_sources({});
    renderer.set_shader_time(render::kCaptureShaderTime);
    gpusafe::set_phase("open: scene");
    if (Status s = renderer.set_scene(std::move(scene)); !s.ok()) return R(diagnostics_of(s));
    // The level's own sources, backdrop included, as the viewport loads it: the stock cubes see it.
    const render::MeshScene mesh =
        gpusafe::cpu_step([&] { return render::build_mesh_scene(renderer.scene(), preview->assets->level_mesh_sources()); });
    if (Status s = renderer.set_mesh_scene(mesh); !s.ok()) return R(diagnostics_of(s));
    renderer.set_hidden_backdrop(doc.hidden_backdrop);   // the faces see the backdrop the viewport shows
    cpu_only.emplace();
    render::LightmapScene lightmaps;
    if (lighting != nullptr) {
        auto provider = std::make_shared<BakedLightmapProvider>(*lighting, snapshot.corpus, snapshot.level);
        lightmaps = render::build_lightmap_scene(doc, renderer.scene(), mesh, *provider);
        Result<std::vector<bakes::BakeLight>> lights = bakes::document_lights(doc, bakes::LightAssignment{});
        if (lights.ok()) lightmaps.runtime_lights = std::move(lights.value());
        preview->lightmaps = std::move(provider);
    } else {
        lightmaps = build_level_lightmaps(snapshot.corpus, snapshot.level, doc, renderer.scene(), mesh);
    }
    cpu_only.reset();
    const bool gi_live = lightmaps.active();
    if (Status s = renderer.set_lightmap_scene(std::move(lightmaps)); !s.ok()) return R(diagnostics_of(s));
    if (Status s = apply_default_look(doc, game_post_effects(doc, snapshot.level, snapshot.parent), gi_live, renderer); !s.ok()) return R(diagnostics_of(s));
    auto materials = gpusafe::cpu_step([&] { return render::build_material_scene(mesh, preview->assets->material_sources()); });
    if (Status s = renderer.set_material_scene(std::move(materials)); !s.ok()) return R(diagnostics_of(s));
    renderer.set_asset_sources({preview->assets->mesh_sources(), preview->assets->material_sources()});
    if (Status s = show_level_canvases(*preview, snapshot); !s.ok()) return R(diagnostics_of(s));
    // The first frames upload the instance ring and settle every streamed texture at its full chain. Then the
    // residency freezes: no texture is re-created and no heap rebuilt while probe faces are in flight.
    constexpr int kSettleFrames = 4;
    renderer.set_capture_residency(render::CaptureResidency::Settle);
    u64 changed = 1;
    for (int frame = 0; frame < kSettleFrames && changed != 0; ++frame) {
        gpusafe::set_phase("upload: settle frame", static_cast<unsigned>(frame) + 1, kSettleFrames);
        const u64 before = renderer.stats().texture_mip_raises + renderer.stats().texture_mip_drops;
        Result<render::CapturedHdrFrame> settled = renderer.capture_with_source(render::FlyCamera{}, 64, 64);
        if (!settled.ok()) return R(diagnostics_of(settled));
        changed = renderer.stats().texture_mip_raises + renderer.stats().texture_mip_drops - before;
    }
    renderer.set_capture_residency(render::CaptureResidency::Frozen);
    render::probe_bake_log("probe-capture: residency settled and frozen (" + std::to_string(renderer.stats().texture_bytes >> 20)
                           + " MB of textures, " + std::to_string(renderer.stats().srv_heap_rebuilds) + " heap rebuilds, slowest GPU submission "
                           + std::to_string(static_cast<int>(renderer.stats().max_submission_ms)) + " ms)");
    return R(std::move(preview));
}

Result<ProbePasses> capture_probe_passes(render::PreviewRenderer& renderer, const bakes::BakeInputs& inputs, u32 passes,
                                         render::ProbeContent content, codecs::BcEncoder& encoder, render::BakeProgress& progress,
                                         const std::atomic<bool>& cancel, ProbePasses* unfinished) {
    using R = Result<ProbePasses>;
    using Ms = std::chrono::duration<double, std::milli>;
    struct ShadingCancel {   // a cancelled bake does not wait out a cold pipeline compile
        render::PreviewRenderer& renderer;
        ShadingCancel(render::PreviewRenderer& r, const std::atomic<bool>& cancel) : renderer(r) { renderer.set_shading_cancel(&cancel); }
        ~ShadingCancel() { renderer.set_shading_cancel(nullptr); }
    } shading_cancel{renderer, cancel};
    Result<std::unique_ptr<render::ProbePrefilter>> prefilter = render::ProbePrefilter::create(renderer.device());
    if (!prefilter.ok()) return R(diagnostics_of(prefilter));
    u64 heap_rebuilds = renderer.stats().srv_heap_rebuilds;
    u64 stream_frames = renderer.stats().stream_frames;
    const std::size_t probes = inputs.probes.size();
    if (probes == 0 && !probecrash_mutant("no_empty_refusal")) {
        return R(std::vector<Diagnostic>{{Severity::Blocking, "BAKE.PROBE.EMPTY",
                                          "The level has no reflection probes to bake. Use Fit reflection probes to layout, or add "
                                          "a probe, then bake again.",
                                          "capture_probe_passes", {}}});
    }
    passes = renderer.lightmaps().probes.active ? std::max(passes, 1u) : 1u;
    ProbePasses  fresh;
    ProbePasses& out = unfinished != nullptr ? *unfinished : fresh;
    if (out.raw.key != inputs.keys.probes || out.passes > passes) out = {};
    const u32 first_pass = std::max(out.passes, 1u);
    progress.done = static_cast<u32>((first_pass - 1) * probes + out.raw.cubes.size());
    progress.total = static_cast<u32>(passes * probes);
    if (progress.done > 0) render::probe_bake_log("probe-capture: goes on after " + std::to_string(progress.done) + " finished captures");
    for (u32 pass = first_pass; pass <= passes; ++pass) {
        if (pass != out.passes) {
            out.reflected = std::move(out.raw);
            out.raw = bakes::RawProbes{};
            out.raw.key = inputs.keys.probes;
            out.captures.assign(probes, {});
            out.capture_ms.assign(probes, 0.0);
            out.prefilter_ms.assign(probes, 0.0);
            out.face_ms.assign(probes, {});
            out.dispatch_max_ms.assign(probes, 0.0);
            out.passes = pass;
        }
        if (pass > 1) {
            gpusafe::set_phase("encode: pass 1 for pass 2's lighting", pass, passes);
            Result<bakes::ProbeArtifacts> encoded = bakes::encode_probes(out.reflected, inputs, encoder);
            if (!encoded.ok()) return R(diagnostics_of(encoded));
            const std::vector<bakes::ArtifactFile>& files = encoded.value().files;
            const auto sidecar = std::find_if(files.begin(), files.end(),
                                              [](const bakes::ArtifactFile& f) { return f.role == bakes::ArtifactRole::ProbeSidecar; });
            if (sidecar == files.end())
                return R(std::vector<Diagnostic>{{Severity::Blocking, "BAKE.PROBE.BIND", "encode_probes wrote no sidecar to reflect.", {}, {}}});
            const auto resource = std::find_if(files.begin(), files.end(),
                                               [](const bakes::ArtifactFile& f) { return f.role == bakes::ArtifactRole::ProbeResource; });
            if (resource == files.end())
                return R(std::vector<Diagnostic>{{Severity::Blocking, "BAKE.PROBE.BIND", "encode_probes wrote no probe resource to reflect.", {}, {}}});
            // The bound set is the level's stock or last baked one; ours may differ in count, place and boxes.
            const Status bound = probecrash_mutant("cubes_only") ? renderer.set_probe_cubes(sidecar->bytes)
                                                                 : renderer.set_probe_set(resource->bytes, sidecar->bytes);
            if (!bound.ok()) return R(diagnostics_of(bound));
            // The set installs at the top of the next frame and swaps the lighting views into a new heap
            // (6b4327f7d). Install it here, between passes, so no face of this pass sees the swap.
            gpusafe::set_phase("upload: pass 1's probes for pass 2", pass, passes);
            Result<render::CapturedHdrFrame> installed = renderer.capture_with_source(render::FlyCamera{}, 64, 64);
            if (!installed.ok()) return R(diagnostics_of(installed));
            heap_rebuilds = renderer.stats().srv_heap_rebuilds;
            stream_frames = renderer.stats().stream_frames;
        }
        content.ambient_specular = pass > 1;
        for (std::size_t i = out.raw.cubes.size(); i < probes; ++i) {
            if (cancel) return R(std::vector<Diagnostic>{cancelled()});
            render::CubeCaptureRequest request;
            request.position = inputs.probes[i].position;
            request.content = content;
            const auto t0 = std::chrono::steady_clock::now();
            gpusafe::set_phase("capture probe", static_cast<unsigned>(i) + 1, static_cast<unsigned>(probes));
            Result<render::CapturedHdrCube> cube = renderer.capture_cube(request);
            std::copy(std::begin(renderer.stats().cube_face_ms), std::end(renderer.stats().cube_face_ms), out.face_ms[i].begin());
            if (!cube.ok()) return R(diagnostics_of(cube));
            const auto t1 = std::chrono::steady_clock::now();
            gpusafe::set_phase("prefilter probe", static_cast<unsigned>(i) + 1, static_cast<unsigned>(probes));
            Result<bakes::ProbeCube> filtered = prefilter.value()->run(cube.value(), inputs.preset.prefilter_samples);
            out.dispatch_max_ms[i] = prefilter.value()->max_dispatch_ms();
            const std::array<double, 6>& f = out.face_ms[i];
            char line[256];
            std::snprintf(line, sizeof line, "probe-capture: pass %u probe %zu faces %.1f %.1f %.1f %.1f %.1f %.1f ms, prefilter max %.1f ms",
                          pass, i, f[0], f[1], f[2], f[3], f[4], f[5], out.dispatch_max_ms[i]);
            render::probe_bake_log(line);
            if (!filtered.ok()) return R(diagnostics_of(filtered));
            if (renderer.stats().srv_heap_rebuilds != heap_rebuilds) {
                return R(std::vector<Diagnostic>{{Severity::Blocking, "BAKE.PROBE.HEAP",
                                                  "Probe capture stopped: the preview rebuilt its descriptor heap while residency was frozen.", {}, {}}});
            }
            if (renderer.stats().stream_frames != stream_frames) {
                return R(std::vector<Diagnostic>{{Severity::Blocking, "BAKE.PROBE.STREAM",
                                                  "Probe capture stopped: texture streaming ran while residency was frozen.", {}, {}}});
            }
            out.capture_ms[i] = Ms(t1 - t0).count();
            out.prefilter_ms[i] = Ms(std::chrono::steady_clock::now() - t1).count();
            filtered.value().index = inputs.probes[i].index;
            out.raw.cubes.push_back(std::move(filtered.value()));
            out.captures[i] = std::move(cube.value());
            ++progress.done;
        }
    }
    char worst[160];
    std::snprintf(worst, sizeof worst, "probe-capture: slowest GPU submission %.1f ms of %llu timed", renderer.stats().max_submission_ms,
                  static_cast<unsigned long long>(renderer.stats().timed_submissions));
    render::probe_bake_log(worst);
    out.reflected = {};
    return R(std::exchange(out, ProbePasses{}));
}

// The probes of the last bake that ended early: stopped, or its GPU was lost.
struct UnfinishedProbes {
    std::mutex  mutex;
    ProbePasses passes;
    static UnfinishedProbes& instance() {
        static UnfinishedProbes kept;
        return kept;
    }
    ProbePasses take() {
        const std::lock_guard lock(mutex);
        return std::exchange(passes, ProbePasses{});
    }
    void keep(ProbePasses unfinished) {
        const std::lock_guard lock(mutex);
        passes = std::move(unfinished);
    }
};

Result<bakes::ProbeArtifacts> bake_level_probes(const ExportSnapshot& snapshot, const bakes::BakeInputs& inputs,
                                                const bakes::LightingArtifacts* lighting, render::BakeProgress& progress,
                                                const std::atomic<bool>& cancel) {
    using R = Result<bakes::ProbeArtifacts>;
    const gpusafe::HeavyGpuJob gpu_job("probe-capture", true, &cancel);   // nests inside a bake's own hold
    if (!gpu_job.held()) return R(std::vector<Diagnostic>{{Severity::Blocking, "BAKE.CANCELLED", "The bake was cancelled.", {}, {}}});
    const auto started = std::chrono::steady_clock::now();
    Result<std::unique_ptr<CapturePreview>> opened = open_capture_preview(snapshot, lighting);
    if (!opened.ok()) return R(diagnostics_of(opened));
    render::PreviewRenderer& renderer = *opened.value()->renderer;
    Result<std::unique_ptr<codecs::BcEncoder>> encoder = render::make_gpu_bc_encoder(renderer.device());
    if (!encoder.ok()) return R(diagnostics_of(encoder));
    ProbePasses         unfinished = UnfinishedProbes::instance().take();
    Result<ProbePasses> captured_passes = capture_probe_passes(renderer, inputs, kProbeCapturePasses, render::ProbeContent{},
                                                               *encoder.value(), progress, cancel, &unfinished);
    if (!captured_passes.ok()) {
        UnfinishedProbes::instance().keep(std::move(unfinished));
        if (gpusafe::device_lost()) render::log_bake_dred(renderer.device());
        return R(diagnostics_of(captured_passes));
    }
    u32 standins = 0;
    for (const render::CapturedHdrCube& cube : captured_passes.value().captures) standins += cube.standins;
    const std::chrono::duration<double, std::milli> captured = std::chrono::steady_clock::now() - started;

    const auto encode_start = std::chrono::steady_clock::now();
    gpusafe::set_phase("encode");
    Result<bakes::ProbeArtifacts> encoded = bakes::encode_probes(captured_passes.value().raw, inputs, *encoder.value());
    if (encoded.ok()) {
        bakes::BakeReport& report = encoded.value().report;
        const std::chrono::duration<double, std::milli> encode_ms = std::chrono::steady_clock::now() - encode_start;
        report.stages.push_back({"open+capture+prefilter", captured.count()});
        report.stages.push_back({"encode", encode_ms.count()});
        report.standins_in_capture = standins;
    }
    return encoded;
}

}  // namespace echo::ui

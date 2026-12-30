#pragma once
#include <array>
#include <optional>

// The reflection-probe bake (BAKE design 4.5): every stock probe captured from the snapshot's
// document on a headless preview of the job's own, prefiltered and encoded into the sidecar.

#include <atomic>
#include <memory>

#include <echo/bakes/bake_types.hpp>
#include <echo/renderer/bake.hpp>
#include <echo/renderer/preview.hpp>
#include <ui/map_builder.hpp>

namespace echo::ui {

class ViewportAssets;
struct CanvasCorpus;

// A headless preview holding `snapshot`'s document as the viewport would draw it, its canvases bound,
// over `lighting` (null: the level's stock lightmaps). Belongs to the thread that opened it.
struct CapturePreview {
    std::unique_ptr<CanvasCorpus>            canvases;   // first: the renderer's canvas raster reads it until it dies
    render::PreviewPtr renderer;
    std::unique_ptr<ViewportAssets>          assets;
    std::shared_ptr<render::LightmapProvider> lightmaps;
    ~CapturePreview();
};
Result<std::unique_ptr<CapturePreview>> open_capture_preview(const ExportSnapshot& snapshot,
                                                             const bakes::LightingArtifacts* lighting);

// Every probe of `inputs.probes` captured in `passes` passes. Pass 1 reflects no probe cube: none of
// ours exists yet, the stock ones are what the bake is compared against, and a from-scratch level has
// none. Each later pass binds the previous pass's cubes, encoded as they ship, and reflects them: the
// stock captures hold reflected reflections (Round 2). Without a bound probe
// scene there is nothing to reflect through, and the bake stops after pass 1. `content.ambient_specular`
// is set per pass. progress.done counts captured probes over all passes.
inline constexpr u32 kProbeCapturePasses = 2;
struct ProbePasses {
    std::vector<render::CapturedHdrCube> captures;   // the last pass, per probe of inputs.probes
    bakes::RawProbes                     raw;        // the same, prefiltered with the quality's sample count
    std::vector<double>                  capture_ms, prefilter_ms;   // the last pass, per probe
    std::vector<std::array<double, 6>>   face_ms;          // the last pass, per probe: each face's GPU-bound time
    std::vector<double>                  dispatch_max_ms;  // the last pass, per probe: its slowest prefilter submission
    u32                                  passes{};   // passes run; while one runs, the pass `raw` belongs to
    bakes::RawProbes                     reflected;  // the pass before, whose cubes this one reflects
};

// `unfinished` receives every finished probe when the capture ends early, and a capture of the same probe key that is
// given it back goes on after them. A slow face or prefilter step never ends the capture; only a lost or hung GPU does.
Result<ProbePasses> capture_probe_passes(render::PreviewRenderer&, const bakes::BakeInputs&, u32 passes,
                                         render::ProbeContent content, codecs::BcEncoder&, render::BakeProgress&,
                                         const std::atomic<bool>& cancel, ProbePasses* unfinished = nullptr);

// capture_probe_passes with kProbeCapturePasses on a headless preview of the snapshot, then encoded. The probes of a
// bake that ended early stay in memory for the next bake of the same level state.
Result<bakes::ProbeArtifacts> bake_level_probes(const ExportSnapshot& snapshot, const bakes::BakeInputs& inputs,
                                                const bakes::LightingArtifacts* lighting, render::BakeProgress& progress,
                                                const std::atomic<bool>& cancel);

}  // namespace echo::ui

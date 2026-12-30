#pragma once

// Reflection-probe coverage and "Fit reflection probes to layout" over an export snapshot
// (REFLECTIONS_PLAN 4.3). Both read the level's static layout through a geometry-only gather, and take
// seconds on a stock level, so the editor runs them as a ProbeJob.

#include <future>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include <echo/bakes/probe_set.hpp>
#include <ui/box_select.hpp>
#include <ui/controller.hpp>
#include <ui/map_builder.hpp>

namespace echo::ui {

struct ProbeCoverage {
    u32 probes{};
    std::vector<bakes::CoverageIssue> issues;
    std::vector<Diagnostic> warnings;   // what the Issues panel shows
};
Result<ProbeCoverage> check_probe_coverage(const ExportSnapshot&, bakes::ProbeProgress* = nullptr);
Result<bakes::ProbeSet> fit_probes_to_layout(const ExportSnapshot&, bakes::ProbeProgress* = nullptr);

struct SurfaceHit {
    Vec3 point;
    Vec3 normal;   // unit, facing the camera
};
inline constexpr f32 kProbeSurfaceOffset = 0.5f;
// "Add reflection probe here": the level's set (the document's, else the stock set a gather reads) plus a
// probe kProbeSurfaceOffset metres off the surface along its normal, as one undo step. With no surface
// under the cursor (the sky) nothing is added and the refusal says why. On the stock set the gather
// takes seconds; the document's own set needs none.
Status add_reflection_probe_here(EditorController&, const ExportSnapshot&, const std::optional<SurfaceHit>&);

// BAKE.PROBE.EMPTY's document half: a bake found no probes, fitted `fitted` and captured it (fit_empty_probes). This
// places that set in the document as one undo entry, with a Warning saying so. Probes the user added while the bake
// ran are kept, with an Info.
Status place_fitted_probes(EditorController&, const bakes::ProbeSet& fitted);

// The viewport's probe icons: probes select like lights. One per probe of the document's own set in front of
// `camera` and on the width x height image, centred at (x, y) and `radius` pixels about it. None with the markers
// layer off, so hidden markers are not selectable, and none for the stock set, which the document does not hold.
struct ProbeIcon {
    u32        row{};
    f32        x{}, y{};
    ScreenRect rect;
};
inline constexpr f32 kProbeIconRadiusPx = 8.f;
std::vector<ProbeIcon> probe_icons(const model::Document&, const render::FlyCamera&, f32 width, f32 height, f32 radius,
                                   bool markers);
// The row whose icon holds pixel (x, y), the nearest centre when icons overlap; empty when none does.
std::optional<u32> probe_icon_at(std::span<const ProbeIcon>, f32 x, f32 y);
// The rows whose icons the drag box covers fully or mostly (kBoxCoverage, the lights' rule), in row order.
std::vector<u32> probes_in_box(std::span<const ProbeIcon>, ScreenRect box);

// One fit or coverage check on a worker thread. Never blocks the caller but in the destructor, which
// cancels and waits for the work to stop; drop a job only once settled() to keep that wait off the UI.
class ProbeJob {
public:
    enum class Kind : u8 { Coverage, Fit };
    ProbeJob(Kind, ExportSnapshot);
    ~ProbeJob() { cancel(); }
    ProbeJob(const ProbeJob&) = delete;
    ProbeJob& operator=(const ProbeJob&) = delete;

    Kind kind() const { return kind_; }
    bool settled() const;
    f32  fraction() const { return progress_->fraction.load(std::memory_order_relaxed); }
    void cancel() { progress_->cancel = true; }
    bool cancelled() const { return progress_->cancel.load(); }
    // Once settled(), and once each; a cancelled job refuses BAKE.CANCELLED.
    Result<bakes::ProbeSet> take_fit() { return fit_.get(); }
    Result<ProbeCoverage>   take_coverage() { return coverage_.get(); }

private:
    Kind                                    kind_;
    std::shared_ptr<bakes::ProbeProgress>   progress_;
    std::future<Result<bakes::ProbeSet>>    fit_;
    std::future<Result<ProbeCoverage>>      coverage_;
};

}  // namespace echo::ui

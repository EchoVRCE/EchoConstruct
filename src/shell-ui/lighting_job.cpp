#include <ui/lighting_job.hpp>
#include <ui/app_jobs.hpp>
#include <ui/job_failure.hpp>
#include <ui/game_names.hpp>
#include <ui/id_name_snapshot.hpp>

#include <algorithm>
#include <chrono>
#include <span>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace echo::ui {

LightingJob::LightingJob(const EditorSession& session, ExplicitSolve solve, std::string level_name)
    : LightingJob(session, std::move(level_name),
                  [request = *session.lighting_request(), names = session.names(), solve](FitProgress& progress) {
                      return derive_requested_lighting(request, names, &progress, solve);
                  }) {}

LightingJob::LightingJob(const EditorSession& session, std::string level_name, Fit fit)
    : level_(session.lighting_request()->level),
      level_name_(std::move(level_name)),
      generation_(session.generation()),
      progress_(std::make_shared<FitProgress>()) {
    foundation::IdNamerSources names{snapshot_id_names(session.document(), session.names()),
                                     game_name_source(session.names_shared())};
    fit_ = ui::app_async([fit = std::move(fit), progress = progress_, names = std::move(names)]() -> Result<DerivedLighting> {
        foundation::ScopedIdNamer scope(names);
        // The editor stays the foreground work; the fit takes what is left.
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        try {
            return fit(*progress);
        } catch (...) {
            return Result<DerivedLighting>(std::vector<Diagnostic>{job_failure("The lighting fit", "LIGHTING.FIT.FAILED")});
        }
    });
}

bool LightingJob::settled() const {
    return !fit_.valid() || fit_.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

f32 LightingJob::fraction() const { return progress_view().fraction; }

FitProgressView LightingJob::progress_view() const {
    const u32 done = progress_->done;   // before total: FitProgress::plan stores total first
    const u32 total = std::max<u32>(progress_->total, 1);
    const f32 now = std::min(1.f, static_cast<f32>(done) / static_cast<f32>(total));
    f32 shown = shown_.load();
    while (now > shown && !shown_.compare_exchange_weak(shown, now)) {}
    const u32 count = progress_->stage_total;
    const u32 index = count ? std::min(progress_->stage_done.load() + 1, count) : 0;
    return {std::max(now, shown), progress_->stage.load(), index, count};
}

LightingJob::Step LightingJob::poll(EditorSession& session) {
    if (session.generation() != generation_) {
        progress_->cancel = true;
        return Step::Stale;
    }
    if (!settled()) return Step::Fitting;
    Result<DerivedLighting> fitted = fit_.get();
    foundation::fill_names(fitted);
    if (progress_->cancel) {
        status_ = Status({{Severity::Info, "BAKE.LIGHTING.SOLVE_STOPPED",
                           "Solving lighting for " + level_name_ + " was stopped. Solve lighting (slow) can start it again.", level_, {}}});
        return Step::Cancelled;
    }
    if (!fitted.ok()) {
        const std::span<const Diagnostic> why = fitted.diagnostics();
        if (!why.empty() && is_deterministic_fit_refusal(why.front().code)) {
            status_ = session.decline_lighting_request(why.front().message);
        } else {
            const std::string message = why.empty() ? std::string("the fit gave no reason") : why.front().message;
            status_ = Status({{Severity::Warning, "BAKE.LIGHTING.SOLVE_FAILED",
                               "Solving lighting for " + level_name_ + " failed (" + message + "). Solve lighting (slow) can try again.",
                               level_, {}}});
        }
        return Step::Failed;
    }
    status_ = session.adopt_derived_lighting(std::move(fitted.value()));
    return Step::Applied;
}

}  // namespace echo::ui

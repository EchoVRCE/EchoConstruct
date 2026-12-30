#pragma once
// A level's lighting derivation (EditorSession::lighting_request) off the UI thread: the unedited stock
// level opens in a session of its own and is fitted (minutes to hours of DXR bakes). It applies only to the
// session generation it was started under; once the level or project changes it is dropped.
#include <atomic>
#include <functional>
#include <future>
#include <memory>
#include <string>

#include <ui/lighting_derivation.hpp>
#include <ui/session.hpp>

namespace echo::ui {

// What the job strip shows of a running solve: the fraction of every planned step, never falling; the stage;
// and within a stage that bakes, the running bake (1-based) of its planned count. Both are 0 for a stage
// without bakes.
struct FitProgressView {
    f32 fraction{};
    FitStage stage{};
    u32 stage_index{}, stage_count{};
};

class LightingJob {
public:
    enum class Step {
        Fitting,
        Stale,       // the session changed since the job started; nothing was applied
        Cancelled,   // stopped: the request stays, so Solve lighting can start it again
        Failed,      // a deterministic refusal declined the request; any other failure keeps it. status() says why
        Applied,
    };
    using Fit = std::function<Result<DerivedLighting>(FitProgress&)>;

    // The session must have a lighting_request(). `level_name` is the level as the user reads it
    // (level_display_name); the outcome messages name it.
    LightingJob(const EditorSession& session, ExplicitSolve, std::string level_name);
    // Runs `fit` in place of the solve, so tests can plant its outcomes. It mints nothing and cannot solve.
    LightingJob(const EditorSession& session, std::string level_name, Fit fit);
    // Cancels, then waits for the fit to stop at its next GPU tile.
    ~LightingJob() { cancel(); }
    LightingJob(const LightingJob&) = delete;
    LightingJob& operator=(const LightingJob&) = delete;

    // Never blocks. Every step but Fitting is final: drop the job (once settled()).
    Step poll(EditorSession& session);
    void cancel() { progress_->cancel = true; }
    bool settled() const;
    f32 fraction() const;
    FitProgressView progress_view() const;

    const std::string& level() const { return level_; }
    const Status&      status() const& { return status_; }
    Status             status() const&& { return status_; }

private:
    std::string                           level_;
    std::string                           level_name_;
    u64                                   generation_{};
    std::shared_ptr<FitProgress>          progress_;
    std::future<Result<DerivedLighting>>  fit_;
    Status                                status_;
    mutable std::atomic<f32>              shown_{0.f};   // the high-water fraction
};

}  // namespace echo::ui

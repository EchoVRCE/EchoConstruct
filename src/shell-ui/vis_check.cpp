#include <ui/vis_check.hpp>
#include <ui/app_jobs.hpp>

#include <echo/distribution/install_detect.hpp>
#include <ui/collision_overlay.hpp>
#include <ui/vis_rooms.hpp>

namespace echo::ui {

std::shared_ptr<VisCheckRun> start_vis_check(EditorController& c, Status& refused) {
    const std::filesystem::path& corpus = c.session().corpus();
    const StockFileFetch files = vis_files(corpus, c.document(), c.session().graphs().get(), c.session().export_map_name());
    Result<VisCheckInput> input = prepare_vis_check(c.document(), &files, vis_scripts_of(c).get());
    if (!input.has_value()) {
        refused = Status(std::vector<Diagnostic>(input.diagnostics().begin(), input.diagnostics().end()));
        return nullptr;
    }
    // The worker holds a raw pointer: ~VisCheckRun waits for the future before its atomics go.
    auto run = std::make_shared<VisCheckRun>();
    run->stamp = vis_check_stamp(c);
    std::optional<EditorController::CollisionBodies> bodies = c.collision_bodies();
    run->report = ui::app_async([self = run.get(), input = std::move(input.value()), bodies = std::move(bodies),
                                                  decode = c.cached_collision_decode()]() mutable -> Result<VisCheckReport> {
        std::vector<Vec3> triangles;
        if (bodies) {
            for (const codecs::Triangle& t : collision_surface(read_collision(*bodies, std::move(decode))))
                triangles.insert(triangles.end(), t.begin(), t.end());
        }
        VisCheckControl control;
        control.cancel = &self->cancel;
        control.progress = [self](double f) { self->progress = f; };
        Result<VisCheckReport> report = run_vis_check(input, triangles, control);
        if (report.has_value()) remember_vis_check(self->stamp, report.value().findings);
        return report;
    });
    return run;
}

}  // namespace echo::ui

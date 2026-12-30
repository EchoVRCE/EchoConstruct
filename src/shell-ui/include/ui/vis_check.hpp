#pragma once
// VZ4-checks: the vis_check job (VISZONES 5.12). The GUI and ec_job start it on the main thread; the plan, the
// collision read and the checks run on a worker, so the UI never waits. Its findings join the preflight until the
// document changes.
#include <atomic>
#include <future>
#include <memory>

#include <echo/assembler/vis_check.hpp>
#include <ui/controller.hpp>
#include <ui/preflight.hpp>

namespace echo::ui {

struct VisCheckRun {
    std::atomic<bool>               cancel{false};
    std::atomic<double>             progress{0};
    VisCheckStamp                   stamp;
    std::future<Result<VisCheckReport>> report;
};

// Main thread. Null with `refused` set when no level is open or the level carries no readable PVS.
std::shared_ptr<VisCheckRun> start_vis_check(EditorController&, Status& refused);

}  // namespace echo::ui

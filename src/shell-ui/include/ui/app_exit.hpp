#pragma once

#include <ui/app_jobs.hpp>
#include <ui/generated_content.hpp>
#include <ui/proof_census.hpp>
#include <ui/screen_catalog.hpp>
#include <ui/screen_edits.hpp>
#include <ui/stock_lift_service.hpp>

#include <echo/scripting/dll_cache.hpp>

namespace echo::ui {

// Stops and joins every editor job. exit() runs it before static destruction (join_jobs_before_exit), so no program's
// main has to; the editor also calls it before it releases the GPU. Safe to call again.
inline void stop_app_jobs() {
    app_closing = true;
    script::ScriptDllCache::stop_shared();   // first: jobs below may wait for a compile
    stop_generated_content();
    shutdown_screen_literals();
    shutdown_stock_lifts();
    shutdown_proof_census();
    screen_edits::wait_for_survey();
    wait_for_app_jobs();
}

}  // namespace echo::ui

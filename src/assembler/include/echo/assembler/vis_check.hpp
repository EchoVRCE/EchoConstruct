#pragma once
// VZ4-checks: the `vis_check` job's document half. prepare_vis_check copies what the check reads out of the Document
// on the thread that owns it; run_vis_check plans, encodes and checks on any thread.
// Nothing of visbuild shows here: shell-ui may not depend on it (layers.txt).
#include <atomic>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <echo/assembler/visibility_policy.hpp>
#include <echo/document-model/document.hpp>
#include <echo_contracts.hpp>

namespace echo {

struct VisCheckState;   // the copied zones, rules, carried PVS and gathered inputs
struct VisCheckInput {
    std::shared_ptr<VisCheckState> state;
};

struct VisCheckControl {
    const std::atomic<bool>*      cancel{};
    std::function<void(double)>   progress;   // 0..1, from the calling thread
};

struct VisCheckReport {
    VisShipKind                  kind{};
    std::string                  why;        // AllVisible: the planner's refusal
    std::vector<VisShipFinding>  findings;   // preflight rows (add_visibility_findings reads them)
    std::size_t                  triangles{};
    double                       ms{};
    double                       plan_ms{};  // plan and encode, part of ms
    u32                          eyes{}, views{}, targets{}, subjects{};
    u64                          segments{}; // oracle queries
};

// Refused when the level carries no readable PVS (VIS.NO_PVS) or the gather fails.
// `files` and `scripts` as plan_shipped_pvs takes them.
Result<VisCheckInput> prepare_vis_check(const model::Document&, const StockFileFetch* files = nullptr, const ScriptReach* scripts = nullptr);
// `triangles` is a flat list, three vertices each: the oracle's blockers. Refused when cancelled.
Result<VisCheckReport> run_vis_check(VisCheckInput&, std::span<const Vec3> triangles, const VisCheckControl& = {});

}  // namespace echo

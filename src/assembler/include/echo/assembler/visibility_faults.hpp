#pragma once

#include <echo/assembler/visibility_policy.hpp>
#include <echo/visbuild/coverage.hpp>
#include <echo/visbuild/vis_build.hpp>

#include <optional>
#include <vector>

namespace echo {

// Must-fail levers for vis_fallback_tests.
struct VisibilityFaults {
    // Puts back the stock PVS carried onto an edited level (the pre-F12 remap, identity instance rows).
    bool remap_edited_levels{};
    // Leaves these inputs out of visibility_edit, so an edit only they see reads as the imported level.
    std::vector<VisibilityInput> unchecked_inputs;
    // Ships the all-visible fallback without its catch-all region (the pre-VZ-FB PVS).
    bool drop_catch_all{};
    // Forwarded to the planner and coverage (VISZONES 7.3 levers).
    visbuild::BuildFaults    build;
    visbuild::CoverageFaults coverage;
    // Replaces the production BuildOptions (T-FALLBACK caps).
    std::optional<visbuild::BuildOptions> options;
};
void set_visibility_faults(const VisibilityFaults&);

}  // namespace echo

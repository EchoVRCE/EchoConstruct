#pragma once
// What the editor and nevr_setup offer next, from the local state and the signed release check (NEVR_DESIGN 4.3, 4.8).
// One decision shared by the status row, the Play panel, the agent op and the console tool.
#include <optional>
#include <string>
#include <string_view>

#include <echo/nevr/nevr_local.hpp>
#include <echo/nevr/nevr_trust.hpp>

namespace echo::nevr {

// Dotted decimal versions ("6.16.5"; a leading 'v' is ignored): -1, 0 or 1. A missing part counts as 0.
int compare_versions(std::string_view a, std::string_view b);

struct NextStep {
    enum class Kind { UpToDate, AheadOfStable, Install, Repair, Update, SelfUpdateComing, PluginOnly, Offline, SourcesDisagree, Held };
    Kind                         kind = Kind::Offline;
    std::optional<InstallAction> action;    // what the consented button runs; empty = nothing to run
    bool                         primary = true;   // false: offered as a secondary "Update now" (self-update will do it)
    std::string                  version;   // the target release
    std::string                  status;    // the status row: "nevr v6.16.5, up to date", "Install nevr", ...
};
// `compat` is the plugin-API verdict for `version` when known; a hold makes Install/Update need a second consent.
NextStep next_step(const NevrInstallState&, const LatestCheck&, const CompatVerdict* compat);

std::string_view plan_kind_name(PlanKind);
std::string_view action_name(InstallAction);

}  // namespace echo::nevr

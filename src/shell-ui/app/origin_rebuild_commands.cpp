// FWR-11: "Rebuild origin records" as the Fix on PRJ.ORIGINS.REFUSED and PRJ.ORIGINS.DAMAGED, in the File menu, and as
// the agent op origins.rebuild (agent/ops_origins.cpp). All three run ui::rebuild_origin_records.
#include <string>
#include <utility>
#include <vector>

#include <echo/persistence/feature_origins.hpp>
#include <ui/fix_registry.hpp>
#include <ui/origin_rebuild.hpp>

#include "command_hooks.hpp"
#include "frame_hooks.hpp"
#include "shell.hpp"

namespace echo::shell {
namespace {

constexpr std::string_view kRebuildLabel = "Rebuild origin records";

Status rebuild_fix(ui::EditorController& c, const ui::PreflightFinding&) {
    Result<ui::OriginRebuildReport> rebuilt = ui::rebuild_origin_records(c);
    if (!rebuilt.has_value()) return Status(std::vector<Diagnostic>(rebuilt.diagnostics().begin(), rebuilt.diagnostics().end()));
    return Status(std::vector{Diagnostic{Severity::Info, "PRJ.ORIGINS.REBUILT", rebuilt.value().text, {}, {}}});
}

const ui::FixHandlerRegistration kRebuildFix{ui::PreflightFix::RebuildOriginRecords, rebuild_fix, ui::FixSafety::Unsafe};
const ui::KnownFixRegistration   kRefusedFix{"PRJ.ORIGINS.REFUSED", ui::PreflightFix::RebuildOriginRecords, kRebuildLabel};
const ui::KnownFixRegistration   kDamagedFix{"PRJ.ORIGINS.DAMAGED", ui::PreflightFix::RebuildOriginRecords, kRebuildLabel};

bool run_rebuild(Shell& s) {
    Result<ui::OriginRebuildReport> rebuilt = ui::rebuild_origin_records(s.controller);
    if (rebuilt.has_value()) {
        toast(s, LogLevel::Info, rebuilt.value().text);
    } else {
        for (const Diagnostic& d : rebuilt.diagnostics()) toast(s, LogLevel::Warning, d.message);
    }
    return true;
}

std::string rebuild_unavailable(const Shell& s) {
    if (!s.controller.session().is_open()) return "Open a map first.";
    return s.controller.document().damaged_feature_origins.empty() ? "This map's origin records are not damaged." : "";
}

// Read by the tests: id, menu, label, shortcut and parity are literals.
const ExtCommandRegistration kRebuildCommand{{"origins.rebuild", "File", "Rebuild origin records", "", "op:origins.rebuild",
                                              run_rebuild, rebuild_unavailable, nullptr}};

}  // namespace
}  // namespace echo::shell

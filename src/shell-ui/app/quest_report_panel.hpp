#pragma once
// The Quest conversion report the user sees (QUEST_EXPORT_DESIGN §6.2): the export card's summary line, the
// Quest report window, the Checks panel's Platforms group and the Inspector's Quest card. All read
// ui::last_quest_report() and fix through ui::apply_quest_fix, as the agent's quest.report and quest.fix do.
#include <echo_contracts.hpp>

#include "shell.hpp"

namespace echo::shell {

// "Quest: 14 converted · 3 dropped · 2 cosmetics unverified [View report]"; hard stops in red. Nothing before the
// first Quest export or check.
void draw_quest_report_summary(Shell&);
void open_quest_report();
// The report itself with its settings, for the window that shows it.
void draw_quest_report(Shell&);
// Publish › Checks: the last Quest report's warnings and hard stops with their fixes, and a link to the report.
void draw_quest_platforms_group(Shell&);
// The Inspector's Quest card: what the last report did to this object, Hide on Quest, LOD bias and Replace model.
void draw_inspector_quest_section(Shell&, const model::Actor&, bool locked);

}  // namespace echo::shell

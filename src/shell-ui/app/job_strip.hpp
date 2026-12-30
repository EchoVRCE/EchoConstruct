#pragma once
#include <echo/foundation/primitives.hpp>

namespace echo::shell {

struct Shell;

// bake_ui.cpp: the running jobs' progress rows (lighting fit, reflection probe job, bake), each with its Cancel.
enum class JobStripStyle : u8 { Toolbar, TopBar, Popover };
bool any_job_running(Shell&);
void draw_job_strip(Shell&, JobStripStyle);

}  // namespace echo::shell

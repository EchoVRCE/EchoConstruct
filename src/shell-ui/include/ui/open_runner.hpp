#pragma once
#include <functional>

#include <echo/foundation/primitives.hpp>

namespace echo::ui {

// Reading a level takes seconds. The editor installs a runner that does it on a worker while its window keeps
// answering, and returns once `work` has. Without one, `work` runs where it is called. The session is the worker's
// until the runner returns, so a runner must let nothing else read it. Install before the first open.
using OpenRunner = std::function<Status(const std::function<Status()>& work)>;
void   set_open_runner(OpenRunner);
Status run_open(const std::function<Status()>& work);

}  // namespace echo::ui

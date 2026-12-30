#pragma once

namespace echo::modules {

// Wave-0 skeleton entry point. Every module has exactly one, so the layer graph is enforced by the
// linker from commit #1: a call into a module outside this module's allowed set in
// design/contracts/layers.txt leaves an unresolved symbol in that module's link probe.
const char* foundation();

}  // namespace echo::modules

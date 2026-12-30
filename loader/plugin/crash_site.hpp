#pragma once

#include "log_sink.hpp"

#include <functional>

namespace echo::maploader::crash_site {

// Arms a first-chance exception recorder. Each fault of a crashing class (access violation, illegal
// instruction, divide by zero, stack overflow, heap corruption) at an address not seen before logs one
// `loader.crash_site` line: the code, module+offset of the fault, the faulting access, the registers
// and the unwound call stack as module+offset. The game writes no minidump, so this line is the only
// record of where a play-start crash happened. At most kMaxSites distinct sites are logged.
inline constexpr int kMaxSites = 16;
void arm(LogSink log, std::function<void()> flush);
void disarm();

}  // namespace echo::maploader::crash_site

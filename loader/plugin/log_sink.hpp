#pragma once

#include <functional>
#include <string_view>

namespace echo::maploader {

// Receives one finished log line (no trailing newline). Cold paths only: never called from a hot hook.
using LogSink = std::function<void(std::string_view line)>;

}  // namespace echo::maploader

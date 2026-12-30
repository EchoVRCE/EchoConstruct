#pragma once
#include <optional>

#include "json_util.hpp"

namespace echo::agent {

// An element is stored by the hash of its name, so an op takes the name typed at create as well as the stored key
// (0x<16 hex>) that find's sub and screen_elements report.
std::optional<u64> element_arg(const Json& v);

}  // namespace echo::agent

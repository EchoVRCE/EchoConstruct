#pragma once
// The direct references of one file, the edge the import and export closures walk. Owned by Q5.
#include <optional>
#include <span>
#include <vector>

#include <echo/quest/keys.hpp>

namespace echo::quest {

// nullopt: this type has no ref decoder yet (the closure census lists it as "refs unknown").
std::optional<std::vector<Win10Key>> direct_refs(Win10Key, std::span<const u8> bytes);

}  // namespace echo::quest

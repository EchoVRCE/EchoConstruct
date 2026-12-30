#include <echo/quest/asset_refs.hpp>

namespace echo::quest {

std::optional<std::vector<Win10Key>> direct_refs(Win10Key, std::span<const u8>) {
    return std::nullopt;
}

}  // namespace echo::quest

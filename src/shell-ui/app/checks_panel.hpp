#pragma once
// Publish › Checks (UI_DESIGN P7): every reason Play or Export would refuse, with its fix, and the Publish toolbar.
#include <cstddef>
#include <cstdint>

#include <ui/preflight.hpp>

namespace echo::shell {

ui::PreflightIntent checks_intent();
void                set_checks_intent(ui::PreflightIntent);

// The Checks body's frames and the allocations made inside it while counting (the Publish selftest reads them).
namespace checks_probe {
struct Counters {
    std::size_t   frames{};
    std::uint64_t allocations{};
};
void     count(bool on);
Counters counters();
}  // namespace checks_probe

}  // namespace echo::shell

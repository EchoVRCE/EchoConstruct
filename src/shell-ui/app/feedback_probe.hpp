#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include <imgui.h>

// Hooks for --selftest-ui-feedback (UI_DESIGN T8): what the toasts and the Ctrl+K palette drew last frame.
namespace echo::shell::feedback_probe {

bool          counting_allocations();
void          add_allocations(std::uint64_t);
std::uint64_t allocations();

}  // namespace echo::shell::feedback_probe

#pragma once
// View > Debug: how the editor viewport draws the level. A view setting, not part of the map and not saved: every
// session starts with it off. The menu and the assistant's `viewport` field `debug` both go through set_debug_view.
#include <array>
#include <optional>
#include <string_view>

#include <echo/renderer/preview.hpp>

namespace echo::shell {

using render::DebugView;

// The values of the `viewport` entity's `debug` field, indexed by DebugView.
inline constexpr std::array<std::string_view, 5> kDebugViewNames{"off", "wireframe", "unlit", "normals", "overdraw"};

inline std::string_view debug_view_name(DebugView view) noexcept { return kDebugViewNames[static_cast<std::size_t>(view)]; }

inline std::optional<DebugView> debug_view_from_name(std::string_view name) noexcept {
    for (std::size_t i = 0; i < kDebugViewNames.size(); ++i) {
        if (kDebugViewNames[i] == name) return static_cast<DebugView>(i);
    }
    return std::nullopt;
}

inline bool g_mutant_debug_view_dropped = false;   // must-fail arm: a chosen view is accepted and not kept

inline DebugView& debug_view_storage() noexcept {
    static DebugView view = DebugView::Off;
    return view;
}
inline DebugView debug_view() noexcept { return debug_view_storage(); }
inline void      set_debug_view(DebugView view) noexcept {
    if (!g_mutant_debug_view_dropped) debug_view_storage() = view;
}

}  // namespace echo::shell

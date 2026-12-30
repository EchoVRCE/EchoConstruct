#pragma once
// Preferences > Interface > Layout as the assistant's `preferences` entity sees it. The editor publishes its setting
// every frame and applies a requested change the way the Preferences row does, so the change is saved like the user's.
#include <optional>
#include <utility>

namespace echo::ui {

struct LayoutPreference {
    bool new_layout{};           // the layout the next start uses
    bool new_layout_running{};   // the layout this run started with; a change takes effect on restart
};

inline LayoutPreference& published_layout_storage() {
    static LayoutPreference published;
    return published;
}
inline std::optional<bool>& requested_layout_storage() {
    static std::optional<bool> requested;
    return requested;
}

inline const LayoutPreference& published_layout() { return published_layout_storage(); }
inline void publish_layout(const LayoutPreference& now) { published_layout_storage() = now; }
inline void request_new_layout(bool on) { requested_layout_storage() = on; }
// What a read sees: a request the editor has not applied yet, else the published setting.
inline bool next_start_new_layout() { return requested_layout_storage().value_or(published_layout_storage().new_layout); }
inline std::optional<bool> take_layout_request() { return std::exchange(requested_layout_storage(), std::nullopt); }

}  // namespace echo::ui

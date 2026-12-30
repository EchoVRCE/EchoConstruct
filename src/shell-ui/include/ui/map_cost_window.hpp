#pragma once
// The Map cost window's open flag. View > Map cost, the status chip, the window's close button, the settings file
// and the agent's `viewport` entity (show_map_cost) share this one value; the chip saves it when it changes.
namespace echo::ui {

inline bool& map_cost_window_storage() {
    static bool open = false;
    return open;
}
inline bool map_cost_window_open() { return map_cost_window_storage(); }
inline void set_map_cost_window_open(bool open) { map_cost_window_storage() = open; }

}  // namespace echo::ui

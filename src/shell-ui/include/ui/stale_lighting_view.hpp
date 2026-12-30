#pragma once
// "Show out-of-date lighting": on stripes the objects that need a bake; off shows them with their last bake, or probe
// light when they have none. The View and Lighting menus, the shortcut, the settings file and the agent's `viewport`
// entity share this one value; bake_ui pushes it to the renderer and saves it when it changes.
namespace echo::ui {

inline bool& stale_lighting_storage() {
    static bool shown = true;
    return shown;
}
inline bool stale_lighting_shown() { return stale_lighting_storage(); }
inline void set_stale_lighting_shown(bool shown) { stale_lighting_storage() = shown; }

}  // namespace echo::ui

#pragma once
#include <string>

#include <imgui.h>

#include <echo/foundation/primitives.hpp>

namespace echo::shell {

enum class Command : u8;

// The chord the user bound to `id`, else `stock`. keymap.cpp (W4-MENUS) calls it in handle_shortcuts and for the
// shortcut text, so a menu shows the key that runs it. Loaded once at start and on a Preferences change, never per frame.
ImGuiKeyChord effective_chord(Command id, ImGuiKeyChord stock);
std::string   chord_text(ImGuiKeyChord);

}  // namespace echo::shell

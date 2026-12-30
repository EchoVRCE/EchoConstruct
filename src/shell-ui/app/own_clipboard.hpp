#pragma once
// A run nobody watches must not read or change the clipboard of the person at this PC. Hidden desktops share it.

namespace echo::shell {

bool on_hidden_desktop();

// Copy and paste stay inside this process from here on. Call it again after creating the ImGui context, which starts with
// the Windows clipboard.
void use_own_clipboard();

}  // namespace echo::shell

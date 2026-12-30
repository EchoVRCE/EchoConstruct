#pragma once

namespace echo::shell {

struct Shell;

// Gameplay > Audio > Import Sound... and Project Sounds...: the sounds this project imported from WAV files.
// Null when an import can run, otherwise the reason it cannot (shown as the disabled item's tooltip).
const char* custom_sound_import_off_reason(Shell&);
// Opens the WAV picker; a picked file opens the window with its name ready to confirm.
void pick_custom_sound_wav(Shell&);
void open_custom_sounds_window();
void draw_custom_sounds_window(Shell&);

}  // namespace echo::shell

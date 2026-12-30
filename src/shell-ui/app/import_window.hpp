#pragma once
// The window "import": models, pictures and sounds, from a file to an object in the map. Pages: "" and "sounds" (the
// map's own sounds: volume, distance, repeat, delete).

#include <filesystem>
#include <span>
#include <string>

#include <echo/foundation/primitives.hpp>

namespace echo::shell {

struct Shell;

// Opens the window on `files`, one after the other. Without files it asks for them first.
void open_import(Shell&, std::span<const std::filesystem::path> files = {});
// Once a frame, the window open or not: files dropped on the editor, and the import that is running.
void tick_import(Shell&);
// window_proc's WM_DROPFILES. `drop` is the message's HDROP; it is released here.
void accept_dropped_files(void* drop);

// ---- What the window asks of import_dialog.cpp: a model, or a picture as a panel to stand in the map.

bool begin_model_import(Shell&, const std::filesystem::path& file);   // false: a file it can't read
void draw_model_import(Shell&);
std::string model_import_waits(Shell&);   // why it can't be added yet; "" when it can
bool        add_model_import(Shell&);     // places it in front of the camera and selects it
void        drop_model_import();
void        tick_model_import(Shell&);
Vec3        point_in_view(const Shell&);  // where the camera looks at a surface, or 10 m ahead

// ---- And of custom_sounds_panel.cpp.

bool begin_sound_import(const std::filesystem::path& file);   // false: a file it can't read
void draw_sound_import(Shell&);
std::string sound_import_waits(Shell&);
bool        finish_sound_import(Shell&, bool place);   // into the map's sounds; `place` also puts it in front of the camera
void        drop_sound_import();
void        draw_own_sounds(Shell&);

}  // namespace echo::shell

#pragma once
#include <filesystem>
#include <string_view>

#include <echo/foundation/primitives.hpp>

namespace echo::shell {

struct Shell;

void   open_versions(Shell&);                                  // File > Versions...
Status save_version(Shell&, std::string_view label);           // File > Save version
void   note_export_version(Shell&, const std::filesystem::path& exported);   // W4-PLAY calls after a successful Export
void   draw_recovery_copy(Shell&);   // the switch and how long after a change it is made
void   draw_versions(Shell&);   // every frame: finishes a version being written, then the old layout's window

}  // namespace echo::shell

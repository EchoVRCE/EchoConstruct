#pragma once
// F3 (FW-FILES, design 2.3): the File Editor panel's entry point for other panels and cards.
#include <echo/foundation/primitives.hpp>

namespace echo::shell {

struct Shell;

enum class FileView : u8 { Form, Text, Viewer };
// Opens (or focuses) the File Editor panel on the file `resource` of the open level, in `view`; Viewer for read-only
// formats. Refuses FILE.OPEN.UNKNOWN when the level does not reference it. Used by FW-COSMETICS's links.
Status open_in_file_editor(Shell&, u64 resource, FileView view = FileView::Form);
// The new layout: a list of the raw game files this map uses. A pick opens it on the Game file page.
void open_game_files(Shell&);
// The new layout, once a frame: opens the file a card asked for through ui::request_file_edit, which has no Shell.
void open_asked_game_file(Shell&);

}  // namespace echo::shell

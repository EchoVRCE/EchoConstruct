// Cut faces: hide, separate or give another material to single faces of an object. The tool is face_tool.cpp's; here it
// borrows Details until Done. Each cut is its own undo step, so there is nothing to apply or take back at the end.
#include "details_sections.hpp"

#include <ui/shell_layout.hpp>

#include "shell.hpp"
#include "viewport_tools.hpp"

namespace echo::shell {
namespace {

void stop(Shell& s) {
    if (face_mode(s)) toggle_face_mode(s);
}

constexpr DetailsTool kCutFaces{
    .title = "Cut faces",
    .banner = [](Shell&) { return std::string("Click a face. Shift adds, Ctrl takes away."); },
    .draw = draw_cut_faces,
    .apply_label = [](Shell&) { return std::string("Done"); },
    .apply = stop,
    .cancel = stop,
};

}  // namespace

const char* cut_faces_unavailable(const Shell& s) {
    if (!s.controller.session().is_open()) return "Open a map first.";
    return s.renderer != nullptr ? "" : "The map view is not running.";
}

void cut_faces(Shell& s) {
    if (*cut_faces_unavailable(s) != '\0') return;
    take_details(s, kCutFaces);   // first: it cancels the job before, which may be this one
    if (!face_mode(s)) toggle_face_mode(s);
}

}  // namespace echo::shell

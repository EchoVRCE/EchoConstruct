#pragma once
// What Details > Look needs from material_panel.cpp: the colours and materials of the selected objects as few plain
// values, and their edits. Each edit reaches every selected object and is one undo step.

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <echo_contracts.hpp>
#include <ui/shell_layout.hpp>

namespace echo::shell {

struct Shell;

namespace look {

// One material the user can change. Objects of one model have one part per material; other selections have one part in
// all, the main material of each object.
struct Part {
    std::string        title;      // "Part 2 of 3"; "" when there is only one
    std::string        material;   // "Mixed" when the objects differ
    std::optional<Rgb> colour;     // sRGB; empty is Mixed
    bool               can_colour{};
    std::optional<f32> shine;      // 0 to 100; empty is Mixed
    bool               can_shine{};
    std::optional<u64> picture;    // the texture that gives the colour, 0: none yet; empty is Mixed
    bool               can_picture{};
    std::string        note;       // what a change here also does, or why there is none
    std::size_t        alike{};    // objects not selected that look the same and that a change can leave out
};
struct State {
    std::vector<Part> parts;
    bool              colouring{};   // a texture is being recoloured; the edit lands when it is ready
    bool              reading{};     // many objects are picked and not all are read yet: no parts until then
    bool              all_alike{};   // changes also reach the objects that look the same; off again with each new pick
};

// Reads the objects again after an edit or another pick, and moves the running jobs on. Cheap otherwise.
const State& sync(Shell&, std::span<const ActorId> actors);

void colour_changed(Shell&, std::size_t part, FieldState, const Rgb& srgb);
void shine_changed(Shell&, std::size_t part, FieldState, const NumberEdit&);
void set_all_alike(bool);
void picture_row(Shell&, std::size_t part);       // the picture on it, and a button for another one
void material_button(Shell&, std::size_t part);   // the material's name; a click lists the others

}  // namespace look

void draw_look_fields(Shell&, const look::State&, std::size_t part);   // details_look.cpp: colour, shine and material of one part
}  // namespace echo::shell

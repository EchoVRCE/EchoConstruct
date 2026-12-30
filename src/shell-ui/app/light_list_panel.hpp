#pragma once
#include <cstdint>
#include <span>
#include <optional>
#include <string>

#include "shell.hpp"

namespace echo::shell {

// The level's lights as the Light list and the Lighting panel show them, rebuilt only when the document changes so
// a steady frame walks no light and formats nothing.
struct LightRow {
    LightId     id{};
    std::string label;
    bool        sun{};
};
struct VolumeRow {
    u32  row{};
    char label[48]{};
};
struct LightIndex {
    std::span<const LightRow>  lights;
    std::span<const VolumeRow> volumes;
    std::optional<std::size_t> sun;   // into lights
    std::size_t                fog_lights{};
};
const LightIndex& light_index(Shell&);
// Every light and light beam, with a search box. A click selects; with Ctrl it adds to the selection or takes from it.
void draw_light_list(Shell&);

// Selftest probe: the heap allocations made inside the Lighting and Light list bodies while counting is on.
namespace lighting_probe {
std::uint64_t allocations();
void          note_body(std::uint64_t allocations);
bool          counting();
bool          skipping_bodies();
}  // namespace lighting_probe

}  // namespace echo::shell

#pragma once
// The Graph panel's minimap: the whole graph in a small box in the canvas corner, drawn from the canvas's cached node
// rects. Canvas units in, minimap pixels out (and back), with no ImGui, so w7_nav_tests checks it directly.
#include <span>

namespace echo::shell {

struct MapRect {
    float x0{}, y0{}, x1{}, y1{};
    bool  empty() const { return x1 <= x0 || y1 <= y0; }
};
struct MapPoint {
    float x{}, y{};
};

struct Minimap {
    MapRect shown;            // the canvas area the box shows: every node and the view, with a margin
    float   scale{};          // box pixels per canvas unit
    float   pad_x{}, pad_y{}; // the box's unused border on each side, which centres `shown` in it
};

// `into` grown to hold `r`; an empty `into` (x0 > x1) becomes `r`.
void include(MapRect& into, const MapRect& r);
// The fit of `content` (every node's rect) and `view` (the canvas area on screen) into a width x height box.
Minimap  fit_minimap(const MapRect& content, const MapRect& view, float width, float height);
MapRect  to_minimap(const Minimap&, const MapRect& canvas);
MapPoint to_canvas(const Minimap&, MapPoint in_box);
// The node under a point of the box: the last of `rects` (in canvas units, drawn on top) whose box rect holds it; -1 for
// none. Empty rects (nodes the canvas hides) never match.
int minimap_node_at(const Minimap&, std::span<const MapRect> rects, MapPoint in_box);

// w7_nav_tests' must-fail lever: a click maps back without the centring border.
void set_minimap_offset_mutant(bool on);

}  // namespace echo::shell

#include "graph_minimap.hpp"

#include <algorithm>

namespace echo::shell {
namespace {

bool g_offset_mutant = false;

}  // namespace

void set_minimap_offset_mutant(bool on) { g_offset_mutant = on; }

void include(MapRect& into, const MapRect& r) {
    if (into.x0 > into.x1) {
        into = r;
        return;
    }
    into.x0 = std::min(into.x0, r.x0);
    into.y0 = std::min(into.y0, r.y0);
    into.x1 = std::max(into.x1, r.x1);
    into.y1 = std::max(into.y1, r.y1);
}

Minimap fit_minimap(const MapRect& content, const MapRect& view, float width, float height) {
    Minimap map;
    map.shown = content;
    include(map.shown, view);
    const float w = std::max(map.shown.x1 - map.shown.x0, 1.0f);
    const float h = std::max(map.shown.y1 - map.shown.y0, 1.0f);
    const float margin = std::max(w, h) * 0.04f;
    map.shown = {map.shown.x0 - margin, map.shown.y0 - margin, map.shown.x0 + w + margin, map.shown.y0 + h + margin};
    const float sw = w + 2 * margin, sh = h + 2 * margin;
    map.scale = std::min(width / sw, height / sh);
    map.pad_x = (width - sw * map.scale) * 0.5f;
    map.pad_y = (height - sh * map.scale) * 0.5f;
    return map;
}

MapRect to_minimap(const Minimap& m, const MapRect& c) {
    return {m.pad_x + (c.x0 - m.shown.x0) * m.scale, m.pad_y + (c.y0 - m.shown.y0) * m.scale,
            m.pad_x + (c.x1 - m.shown.x0) * m.scale, m.pad_y + (c.y1 - m.shown.y0) * m.scale};
}

MapPoint to_canvas(const Minimap& m, MapPoint p) {
    const float pad_x = g_offset_mutant ? 0.0f : m.pad_x, pad_y = g_offset_mutant ? 0.0f : m.pad_y;
    return {m.shown.x0 + (p.x - pad_x) / m.scale, m.shown.y0 + (p.y - pad_y) / m.scale};
}

int minimap_node_at(const Minimap& m, std::span<const MapRect> rects, MapPoint p) {
    const MapPoint at = to_canvas(m, p);
    for (std::size_t i = rects.size(); i-- > 0;) {
        const MapRect& r = rects[i];
        if (!r.empty() && at.x >= r.x0 && at.x <= r.x1 && at.y >= r.y0 && at.y <= r.y1) return static_cast<int>(i);
    }
    return -1;
}

}  // namespace echo::shell

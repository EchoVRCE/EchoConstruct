#pragma once
// VZ5a (VISZONES_DESIGN §8.1): visibility zones as viewport boxes. The zones as drawn, their cached wires, the
// commands a handle drag, an add or a delete makes, and the viewport state the overlay, the Gizmos menu and tests
// share. No ImGui.
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <echo/persistence/vis_zones.hpp>
#include <ui/inspect_setup.hpp>

namespace echo::ui {

// 0xRRGGBBAA, as handle colours are.
inline constexpr u32 kUserVisZoneRgba = 0x5CE08AFFu;
inline constexpr u32 kStockVisZoneRgba = 0xE8A23CFFu;
inline constexpr u32 kSelectedVisZoneRgba = 0xF060F0FFu;

struct VisZoneShape {
    model::VisZoneId id{};
    Obb              box{};
    bool             stock{};
    std::string      label;   // the zone's name, else "Stock zone <volume>"
};

// The zones as drawn: live stock zones in carried order (an edited box replaces the carried one), then user zones
// by id. `carried` is persist::vis_carried_volumes; a stock edit past it is skipped. `out` is reused.
void vis_zone_shapes(const model::VisZoneModel&, std::span<const Obb> carried, std::vector<VisZoneShape>& out);

// One undo step giving zone `id` the box `next`, its half size clamped to the allowed range: a user zone's box, or a
// stock zone's edited box. Refused as author_set_vis_zones refuses, and VIS.MODEL.MISSING_ZONE for a zone that is
// missing or deleted.
Result<persist::AuthoredCommand> author_vis_zone_box(const model::Document&, model::VisZoneId, Obb next, std::string label);

// One undo step adding an axis-aligned Rules zone named "Zone <n>" over `box` (its rotation is kept, its half size
// clamped to the allowed range).
Result<persist::AuthoredCommand> author_new_vis_zone(const model::Document&, Obb box, std::string label,
                                                     const persist::VisIdSource& ids = {});

// The axis-aligned box around `points`, padded by `pad` metres on every side; nullopt when there are none.
std::optional<Obb> vis_zone_box_around(std::span<const Vec3> points, f32 pad);

// The twelve edges of `box` as handle wires, appended to `out`.
void vis_zone_wires(const Obb& box, u32 colour_rgba, bool dashed, std::vector<inspect::HandleLine>& out);

// The zones and their wires, rebuilt only when the zone model, the open document or its resource list changes, so a
// frame with nothing edited copies wires instead of rebuilding them.
class VisZoneGeometry {
public:
    void refresh(const model::Document&, u64 document_generation);
    std::span<const VisZoneShape> zones() const { return zones_; }
    // Twelve per zone, in zones() order.
    std::span<const inspect::HandleLine> wires() const { return wires_; }
    u64 builds() const { return builds_; }

private:
    bool                             built_ = false;
    u64                              generation_ = 0;
    const model::Resource*           resources_ = nullptr;
    std::size_t                      resource_count_ = 0;
    model::VisZoneModel              model_;
    std::vector<VisZoneShape>        zones_;
    std::vector<inspect::HandleLine> wires_;
    u64                              builds_ = 0;
};

// Adds a zone over `box` (see author_new_vis_zone) as one undo step, selects it and shows the zones.
Status add_vis_zone(EditorController&, const Obb& box, const persist::VisIdSource& ids = {});
// Deletes the selected zone as one undo step (author_delete_vis_zone) and clears the selection.
Status delete_selected_vis_zone(EditorController&);

// The one the viewport overlay draws from.
VisZoneGeometry& vis_zone_geometry();

bool vis_zones_visible();
void set_vis_zones_visible(bool);
std::optional<model::VisZoneId> selected_vis_zone();
void select_vis_zone(std::optional<model::VisZoneId>);

}  // namespace echo::ui

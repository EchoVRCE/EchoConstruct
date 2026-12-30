// VZ5a: visibility zones in the viewport. Every zone is a wire box with its name; clicking a zone's centre dot
// selects it (dragging the dot moves it), and the selected zone gets box handles: faces resize one side, the centre
// moves, the rings turn. Each drag is one undo step through the VZ1 author functions; Delete removes the zone.
#include <ui/inspect.hpp>
#include <ui/inspect_setup.hpp>
#include <ui/vis_zone_gizmos.hpp>

#include <array>
#include <optional>
#include <string>
#include <vector>

namespace echo::ui {
namespace {

using inspect::HandleState;

constexpr u32 kSelectedHandle = 1;
constexpr u32 kFirstPointHandle = 2;

struct Refusal {
    model::VisZoneId zone{};
    std::string      message;
};
Refusal g_refusal;   // the last refused edit; shown under that zone until the next edit lands

Vec3 label_point(const Obb& box) {
    const Vec3 up = inspect::rotate(box.rot, {0.f, box.half.y, 0.f});
    return {box.pos.x + up.x, box.pos.y + up.y, box.pos.z + up.z};
}

void submit(inspect::OverlayHandleContext& h, model::VisZoneId zone, Result<persist::AuthoredCommand> authored, std::string_view label) {
    Status status;
    if (authored.has_value()) status = h.submit(std::move(authored.value()), label);
    else for (const Diagnostic& d : authored.diagnostics()) status.add(d);
    g_refusal = {zone, !status.ok() && !status.diagnostics().empty() ? status.diagnostics().front().message : std::string()};
}

void draw_zones(inspect::OverlayHandleContext& h) {
    const model::Document& doc = h.document();
    VisZoneGeometry&       geometry = vis_zone_geometry();
    geometry.refresh(doc, h.document_generation());
    const std::span<const VisZoneShape>        zones = geometry.zones();
    const std::span<const inspect::HandleLine> wires = geometry.wires();

    std::optional<std::size_t> picked;
    if (const std::optional<model::VisZoneId> selected = selected_vis_zone()) {
        for (std::size_t i = 0; i < zones.size() && !picked; ++i) {
            if (zones[i].id == *selected) picked = i;
        }
        if (!picked) select_vis_zone(std::nullopt);
    }
    if (picked) {
        inspect::add_handle_lines(wires.first(*picked * 12));
        inspect::add_handle_lines(wires.subspan((*picked + 1) * 12));
    } else {
        inspect::add_handle_lines(wires);
    }

    for (std::size_t i = 0; i < zones.size(); ++i) {
        if (picked && *picked == i) continue;
        const VisZoneShape& zone = zones[i];
        const u32           colour = zone.stock ? kStockVisZoneRgba : kUserVisZoneRgba;
        inspect::add_handle_text({label_point(zone.box), colour, zone.label});
        Vec3              centre = zone.box.pos;
        const HandleState state = h.point(kFirstPointHandle + static_cast<u32>(i), centre, {.colour_rgba = colour});
        if (state != HandleState::Dragging && state != HandleState::Released) continue;
        Obb moved = zone.box;
        moved.pos = centre;
        if (state == HandleState::Dragging) {
            std::vector<inspect::HandleLine> preview;
            vis_zone_wires(moved, colour, true, preview);
            inspect::add_handle_lines(preview);
            continue;
        }
        select_vis_zone(zone.id);
        if (!model::vis_bits_equal(moved, zone.box)) submit(h, zone.id, author_vis_zone_box(doc, zone.id, moved, "Move visibility zone"), "Move visibility zone");
    }

    if (!picked) return;
    const VisZoneShape& zone = zones[*picked];
    Obb                 box = zone.box;
    inspect::add_handle_text({label_point(zone.box), kSelectedVisZoneRgba, zone.label});
    const HandleState state = h.box(kSelectedHandle, box, {.colour_rgba = kSelectedVisZoneRgba});
    if (state == HandleState::Released && !model::vis_bits_equal(box, zone.box)) {
        submit(h, zone.id, author_vis_zone_box(doc, zone.id, box, "Resize visibility zone"), "Resize visibility zone");
    }
    if (h.action(kSelectedHandle) == inspect::HandleAction::Delete) {
        const model::VisZoneId id = zone.id;
        submit(h, id, persist::author_delete_vis_zone(doc, id, "Delete visibility zone"), "Delete visibility zone");
        if (g_refusal.message.empty()) select_vis_zone(std::nullopt);
    }
    // After the edits above: a refusal they make replaces the message this view reads.
    if (g_refusal.zone == zone.id && !g_refusal.message.empty()) inspect::add_handle_text({zone.box.pos, 0xFF7066FFu, g_refusal.message});
}

const inspect::HandleOverlayRegistration kOverlay{{"Visibility zones", vis_zones_visible, draw_zones}};

}  // namespace
}  // namespace echo::ui

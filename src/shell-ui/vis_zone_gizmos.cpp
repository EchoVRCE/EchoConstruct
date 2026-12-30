#include <ui/vis_zone_gizmos.hpp>

#include <ui/handle_math.hpp>

#include <algorithm>
#include <array>
#include <limits>
#include <set>

namespace echo::ui {
namespace {

using model::VisZoneId;
using model::kVisStockZoneBit;

Result<persist::AuthoredCommand> refused(std::string code, std::string message) {
    return Result<persist::AuthoredCommand>(std::vector<Diagnostic>{{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
}

Status refusal_of(const Result<persist::AuthoredCommand>& r) {
    Status status;
    for (const Diagnostic& d : r.diagnostics()) status.add(d);
    return status;
}

f32 clamp_half(f32 h) { return std::clamp(h, persist::kVisMinHalf, persist::kVisMaxHalf); }
Obb clamped(Obb box) {
    box.half = {clamp_half(box.half.x), clamp_half(box.half.y), clamp_half(box.half.z)};
    return box;
}

std::string stock_label(u32 volume) { return "Stock zone " + std::to_string(volume); }

bool g_visible = false;
std::optional<VisZoneId> g_selected;

}  // namespace

void vis_zone_shapes(const model::VisZoneModel& m, std::span<const Obb> carried, std::vector<VisZoneShape>& out) {
    out.clear();
    out.reserve(carried.size() + m.user.size());
    auto edit = m.stock.begin();   // sorted by volume
    for (u32 volume = 0; volume < carried.size(); ++volume) {
        while (edit != m.stock.end() && edit->volume < volume) ++edit;
        const model::VisStockZoneEdit* e = edit != m.stock.end() && edit->volume == volume ? &*edit : nullptr;
        if (e != nullptr && e->deleted) continue;
        out.push_back({kVisStockZoneBit | volume, e != nullptr && e->box ? *e->box : carried[volume], true,
                       e != nullptr && !e->name.empty() ? e->name : stock_label(volume)});
    }
    for (const model::VisUserZone& z : m.user) out.push_back({z.id, z.box, false, z.name});
}

Result<persist::AuthoredCommand> author_vis_zone_box(const model::Document& doc, VisZoneId id, Obb next, std::string label) {
    model::VisZoneModel model = doc.vis_zones;
    next = clamped(next);
    if ((id & kVisStockZoneBit) != 0) {
        const u64 volume = id & ~kVisStockZoneBit;
        if (volume > std::numeric_limits<u32>::max()) return refused("VIS.MODEL.MISSING_ZONE", "That stock zone does not exist.");
        auto it = std::lower_bound(model.stock.begin(), model.stock.end(), volume,
                                   [](const model::VisStockZoneEdit& e, u64 v) { return e.volume < v; });
        if (it != model.stock.end() && it->volume == volume) {
            if (it->deleted) return refused("VIS.MODEL.MISSING_ZONE", "That stock zone was deleted.");
            it->box = next;
        } else {
            model::VisStockZoneEdit e;
            e.volume = static_cast<u32>(volume);
            e.box = next;
            model.stock.insert(it, std::move(e));
        }
    } else {
        auto it = std::lower_bound(model.user.begin(), model.user.end(), id, [](const model::VisUserZone& z, VisZoneId v) { return z.id < v; });
        if (it == model.user.end() || it->id != id) return refused("VIS.MODEL.MISSING_ZONE", "That zone no longer exists.");
        it->box = next;
    }
    return persist::author_set_vis_zones(doc, std::move(model), std::move(label));
}

Result<persist::AuthoredCommand> author_new_vis_zone(const model::Document& doc, Obb box, std::string label, const persist::VisIdSource& ids) {
    std::set<std::string, std::less<>> taken;
    for (const model::VisUserZone& z : doc.vis_zones.user) taken.insert(z.name);
    std::size_t n = 1;
    while (taken.contains("Zone " + std::to_string(n))) ++n;
    model::VisUserZone zone;
    zone.name = "Zone " + std::to_string(n);
    zone.box = clamped(box);
    zone.mode = model::VisZoneMode::Rules;
    return persist::author_add_vis_zone(doc, std::move(zone), std::move(label), ids);
}

std::optional<Obb> vis_zone_box_around(std::span<const Vec3> points, f32 pad) {
    if (points.empty()) return std::nullopt;
    Vec3 lo = points.front(), hi = points.front();
    for (const Vec3& p : points) {
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    Obb box;
    box.pos = {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
    box.rot = Quat{};
    box.half = {(hi.x - lo.x) * 0.5f + pad, (hi.y - lo.y) * 0.5f + pad, (hi.z - lo.z) * 0.5f + pad};
    return box;
}

void vis_zone_wires(const Obb& box, u32 colour_rgba, bool dashed, std::vector<inspect::HandleLine>& out) {
    std::array<Vec3, 8> corner;
    for (int i = 0; i < 8; ++i) {
        const Vec3 local{(i & 1) ? box.half.x : -box.half.x, (i & 2) ? box.half.y : -box.half.y, (i & 4) ? box.half.z : -box.half.z};
        const Vec3 r = inspect::rotate(box.rot, local);
        corner[static_cast<std::size_t>(i)] = {box.pos.x + r.x, box.pos.y + r.y, box.pos.z + r.z};
    }
    for (int i = 0; i < 8; ++i) {
        for (const int bit : {1, 2, 4}) {
            if ((i & bit) == 0) out.push_back({corner[static_cast<std::size_t>(i)], corner[static_cast<std::size_t>(i | bit)], colour_rgba, dashed});
        }
    }
}

void VisZoneGeometry::refresh(const model::Document& doc, u64 document_generation) {
    if (built_ && generation_ == document_generation && resources_ == doc.resources.data() && resource_count_ == doc.resources.size()
        && model_ == doc.vis_zones) {
        return;
    }
    built_ = true;
    generation_ = document_generation;
    resources_ = doc.resources.data();
    resource_count_ = doc.resources.size();
    model_ = doc.vis_zones;
    const std::optional<std::vector<Obb>> carried = persist::vis_carried_volumes(doc);
    vis_zone_shapes(model_, carried ? std::span<const Obb>(*carried) : std::span<const Obb>(), zones_);
    wires_.clear();
    wires_.reserve(zones_.size() * 12);
    for (const VisZoneShape& z : zones_) vis_zone_wires(z.box, z.stock ? kStockVisZoneRgba : kUserVisZoneRgba, false, wires_);
    ++builds_;
}

Status add_vis_zone(EditorController& c, const Obb& box, const persist::VisIdSource& ids) {
    const model::Document& doc = c.document();
    Result<persist::AuthoredCommand> authored = author_new_vis_zone(doc, box, "Add visibility zone", ids);
    if (!authored.has_value()) return refusal_of(authored);
    std::set<VisZoneId> before;
    for (const model::VisUserZone& z : doc.vis_zones.user) before.insert(z.id);
    Status status = c.submit_command(std::move(authored.value()), "Add visibility zone");
    if (!status.ok()) return status;
    for (const model::VisUserZone& z : c.document().vis_zones.user) {
        if (!before.contains(z.id)) select_vis_zone(z.id);
    }
    set_vis_zones_visible(true);
    return status;
}

Status delete_selected_vis_zone(EditorController& c) {
    if (!g_selected) return Status();
    Result<persist::AuthoredCommand> authored = persist::author_delete_vis_zone(c.document(), *g_selected, "Delete visibility zone");
    if (!authored.has_value()) return refusal_of(authored);
    Status status = c.submit_command(std::move(authored.value()), "Delete visibility zone");
    if (status.ok()) g_selected.reset();
    return status;
}

VisZoneGeometry& vis_zone_geometry() {
    static VisZoneGeometry geometry;
    return geometry;
}

bool vis_zones_visible() { return g_visible; }
void set_vis_zones_visible(bool on) { g_visible = on; }
std::optional<VisZoneId> selected_vis_zone() { return g_selected; }
void select_vis_zone(std::optional<VisZoneId> id) { g_selected = id; }

}  // namespace echo::ui

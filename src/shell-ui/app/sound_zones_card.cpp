#include "sound_zones_card.hpp"

#include <ui/audio_parts.hpp>
#include <ui/controller.hpp>
#include <echo/persistence/inherited.hpp>

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include <ui/shell_layout.hpp>

#include "commands.hpp"
#include "panels.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

// Sound labels name stock levels the way every editor text does. Installed before main, so before the
// catalog's background pass builds a label.
[[maybe_unused]] const bool kSoundLabelsNameLevels = (ui::install_level_display_name(&level_display_name), true);

struct ZoneCard {
    u64                                          key = ~u64{0};
    std::shared_ptr<const ui::SoundEventCatalog> catalog;
    std::optional<codecs::SoundVolumesData>      zones;
    std::vector<u32>                             buses;
    std::optional<u32>                           selected;
    std::optional<u32>                           buffered;   // the zone the widget values below were read from
    Vec3                                         centre{}, size{};
    f32                                          level{};
    std::string                                  refusal;
    int                                          shown_frame = -100;
};
ZoneCard g_card;

// Changes with every edit, undo, redo and open, so the scene is decoded only when it may have changed.
u64 history_key(Shell& s) {
    u64 key = s.doc_revision;
    for (const ui::EditorController::HistoryStep& step : s.controller.history_steps()) key = key * 1000003u + static_cast<u64>(step.done) + 1;
    return key;
}

void refresh(Shell& s) {
    std::shared_ptr<const ui::SoundEventCatalog> catalog = ui::sound_events();
    const u64 key = history_key(s);
    if (key == g_card.key && catalog == g_card.catalog) return;
    g_card.key = key;
    g_card.catalog = std::move(catalog);
    g_card.zones = s.controller.sound_zones();
    g_card.buses = s.controller.sound_zone_buses();
    g_card.buffered.reset();
    if (g_card.selected && (!g_card.zones || *g_card.selected >= g_card.zones->volumes.size())) g_card.selected.reset();
}

u32 zones_using(u32 bus) {
    u32 n = 0;
    for (const codecs::SoundVolume& v : g_card.zones->volumes) n += !v.aux_sends.empty() && v.aux_sends.front().bus == bus;
    return n;
}

std::string bus_label(u32 bus) {
    std::string label = ui::aux_bus_label(bus);
    if (const u32 n = zones_using(bus); n > 0) label += " (" + std::to_string(n) + (n == 1 ? " zone here)" : " zones here)");
    return label;
}

std::string zone_label(const codecs::SoundVolume& zone, u32 index) {
    std::string label = "Zone " + std::to_string(index + 1);
    if (!zone.aux_sends.empty()) label += "  " + ui::aux_bus_label(zone.aux_sends.front().bus);
    if (const std::optional<persist::SoundZoneBox> box = persist::sound_zone_bounds(zone)) {
        char size[64];
        std::snprintf(size, sizeof size, "  %.3g x %.3g x %.3g m", 2.f * box->half.x, 2.f * box->half.y, 2.f * box->half.z);
        label += size;
    }
    return label;
}

void commit(Shell& s, const persist::SoundZoneEdit& edit) {
    const Status status = s.controller.set_sound_zone(*g_card.selected, edit);
    g_card.refusal.clear();
    for (const Diagnostic& d : status.diagnostics()) {
        if (g_card.refusal.empty()) g_card.refusal = d.message;
    }
    g_card.buffered.reset();
}

void draw_zone(Shell& s, u32 index) {
    const codecs::SoundVolume& zone = g_card.zones->volumes[index];
    const std::optional<persist::SoundZoneBox> bounds = persist::sound_zone_bounds(zone);
    const bool resizable = persist::sound_zone_is_box(zone);
    if (g_card.buffered != index) {
        g_card.buffered = index;
        g_card.centre = bounds ? bounds->center : Vec3{};
        g_card.size = bounds ? Vec3{2.f * bounds->half.x, 2.f * bounds->half.y, 2.f * bounds->half.z} : Vec3{};
        g_card.level = zone.aux_sends.empty() ? 1.f : zone.aux_sends.front().level;
    }
    char heading[32];
    std::snprintf(heading, sizeof heading, "Zone %u", index + 1);
    kit::SubHeading(ui::shown_text(heading));

    const std::string preview = zone.aux_sends.empty() ? std::string("None") : bus_label(zone.aux_sends.front().bus);
    if (kit::BeginCombo(kit::label("Reverb"), kit::opt_text(preview.c_str()))) {
        if (g_card.buses.empty()) kit::TextDisabled(kit::format("%s", ui::sound_events_unavailable().c_str()));
        for (const u32 bus : g_card.buses) {
            const bool current = !zone.aux_sends.empty() && zone.aux_sends.front().bus == bus;
            if (kit::Selectable(kit::label(bus_label(bus).c_str()), current) && !current) commit(s, {.bus = bus});
        }
        ImGui::EndCombo();
    }
    kit::SetItemTooltip([&] { return kit::format("%s", "The Wwise auxiliary bus (the reverb) a listener inside this zone sends to: the buses the game's sound banks define."); });

    kit::BeginDisabled(zone.aux_sends.empty(), "why.sound.no_sends");
    kit::SliderFloat(kit::label("Send level"), &g_card.level, 0.f, 1.f, "%.2f");
    if (ImGui::IsItemDeactivatedAfterEdit()) commit(s, {.level = g_card.level});
    kit::EndDisabled();
    kit::SetItemTooltip([&] { return kit::format("%s", "How much of the sound inside goes to the reverb, 0 to 1. Stock zones use 1."); });

    kit::BeginDisabled(!bounds, "why.sound.no_bounds");
    kit::DragFloat3(kit::label("Centre"), &g_card.centre.x, 0.05f, 0.f, 0.f, "%.2f m");
    if (ImGui::IsItemDeactivatedAfterEdit()) commit(s, {.center = g_card.centre});
    kit::EndDisabled();
    if (resizable) {
        kit::DragFloat3(kit::label("Size"), &g_card.size.x, 0.05f, 0.01f, 200000.f, "%.2f m");
        if (ImGui::IsItemDeactivatedAfterEdit()) commit(s, {.half_extents = Vec3{0.5f * g_card.size.x, 0.5f * g_card.size.y, 0.5f * g_card.size.z}});
    } else if (bounds) {
        kit::TextDisabled(kit::format("Its stock shape (%zu boxes, some turned) can be moved, not resized.", zone.hulls.size()));
    }

    for (std::size_t i = 1; i < zone.aux_sends.size(); ++i) {
        kit::TextDisabled(kit::format("Also sends to %s at %.2f (kept as stored).", ui::aux_bus_label(*g_card.catalog, zone.aux_sends[i].bus).c_str(), zone.aux_sends[i].level));
    }
    for (const codecs::SoundVolumeEvent& e : zone.events) {
        const std::string sound = ui::sound_event_name(*g_card.catalog, e.event);
        kit::TextDisabled(kit::format("Plays %s, value %g (kept as stored).", sound.c_str(), e.value));
    }
    if (!zone.links.empty()) kit::TextDisabled(kit::format("Linked to %zu other zones (kept as stored).", zone.links.size()));
    if (!g_card.refusal.empty()) kit::TextColored(to_vec4(tok::warn), kit::format("%s", g_card.refusal.c_str()));
}

void draw_zone_list(Shell& s) {
    if (!g_card.zones) {
        kit::TextDisabled(kit::format("%s", "This level's scene file could not be read, so it holds no sound zones to edit."));
        return;
    }
    if (g_card.zones->volumes.empty()) kit::TextWrapped(kit::format("%s", "No sound zones yet. Echo area in Library > Sounds places one."));
    for (u32 i = 0; i < g_card.zones->volumes.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        if (kit::Selectable(kit::label(zone_label(g_card.zones->volumes[i], i).c_str()), g_card.selected == i)) {
            g_card.selected = i;
            g_card.buffered.reset();
            g_card.refusal.clear();
        }
        ImGui::PopID();
    }
    if (g_card.selected) draw_zone(s, *g_card.selected);
}

void draw_echo_area(Shell& s, u32 index) {
    const codecs::SoundVolume                 zone = g_card.zones->volumes[index];   // a copy: an edit reads the areas again
    const std::optional<persist::SoundZoneBox> bounds = persist::sound_zone_bounds(zone);

    std::vector<std::string> names;
    std::optional<int>       now;
    for (std::size_t i = 0; i < g_card.buses.size(); ++i) {
        names.push_back(ui::aux_bus_label(g_card.buses[i]));
        if (!zone.aux_sends.empty() && zone.aux_sends.front().bus == g_card.buses[i]) now = static_cast<int>(i);
    }
    std::vector<ui::UserText> shown;
    for (const std::string& name : names) shown.push_back(ui::shown_text(name));
    int picked = 0;
    if (choice_field(kit::label("Echo type"), shown, now, picked)) commit(s, {.bus = g_card.buses[static_cast<std::size_t>(picked)]});
    item_tooltip("ux2.echo.type");

    NumberEdit edit;
    if (!zone.aux_sends.empty()) {
        const double strength = zone.aux_sends.front().level * 100.0;
        if (slider_field(kit::label("Strength"), strength, {.min = 0, .max = 100, .unit = "%", .decimals = 0}, edit))
            commit(s, {.level = static_cast<f32>(edit.on(strength) / 100.0)});
        item_tooltip("ux2.echo.strength");
    }
    if (bounds) {
        const auto xyz = [](const Vec3& v, double by) { return std::array<std::optional<double>, 3>{v.x * by, v.y * by, v.z * by}; };
        const auto axis_of = [](Vec3& v, int axis) -> f32& { return axis == 0 ? v.x : axis == 1 ? v.y : v.z; };
        int        axis = 0;
        Vec3       centre = bounds->center, half = bounds->half;
        if (xyz_field(kit::label("Position"), xyz(centre, 1), NumberSpec{.unit = "m"}, axis, edit)) {
            axis_of(centre, axis) = static_cast<f32>(edit.on(axis_of(centre, axis)));
            commit(s, {.center = centre});
        }
        if (!persist::sound_zone_is_box(zone)) {
            kit::TextDisabled("Its shape comes from the original level. You can move it, but not resize it.");
        } else if (xyz_field(kit::label("Size"), xyz(half, 2), NumberSpec{.min = 0.01, .max = 200000, .unit = "m"}, axis, edit)) {
            axis_of(half, axis) = static_cast<f32>(edit.on(axis_of(half, axis) * 2.0) / 2.0);
            commit(s, {.half_extents = half});
        }
    }
    if (!g_card.refusal.empty()) kit::TextColored(to_vec4(tok::warn), kit::format("%s", g_card.refusal.c_str()));
    if (kit::Button(ICON_LC_TRASH_2 "  Delete echo area", kit::Kind::Danger, kit::Size::Sm)) {
        const Status gone = s.controller.delete_sound_zone(index);
        if (gone.ok()) g_card.selected.reset();
        else message(s, gone.diagnostics().empty() ? "It could not be deleted." : gone.diagnostics().front().message);
    }
}

}  // namespace

void draw_echo_areas(Shell& s) {
    refresh(s);
    g_card.shown_frame = ImGui::GetFrameCount();
    kit::SubHeading("Echo areas");
    if (!g_card.zones) return kit::TextDisabled("This map can't hold echo areas: its scene file could not be read.");
    if (g_card.zones->volumes.empty()) return kit::TextDisabled("None yet. Place one from Library > Sounds > Echo area.");
    for (u32 i = 0; g_card.zones && i < g_card.zones->volumes.size(); ++i) {
        const codecs::SoundVolume& zone = g_card.zones->volumes[i];
        std::string                name = "Echo area " + std::to_string(i + 1);
        if (!zone.aux_sends.empty()) name += "  " + ui::aux_bus_label(zone.aux_sends.front().bus);
        ImGui::PushID(static_cast<int>(i));
        if (kit::Selectable(kit::label((name + "###area").c_str()), g_card.selected == i)) {
            g_card.selected = g_card.selected == i ? std::nullopt : std::optional(i);
            g_card.refusal.clear();
        }
        if (g_card.selected == i) draw_echo_area(s, i);
        ImGui::PopID();
    }
}

void draw_sound_zones_card(Shell& s) {
    refresh(s);
    g_card.shown_frame = ImGui::GetFrameCount();
    kit::GroupLabel("LEVEL-WIDE");
    const bool open = kit::BeginCard("insp.sound_zones", "Sound zones", {.icon = ICON_LC_AUDIO_LINES, .default_open = true});
    if (open) draw_zone_list(s);
    kit::EndCard();
}

Status place_reverb_zone(Shell& s, const Vec3& floor) {
    const Vec3 half = persist::kReverbZoneHalfExtents;
    u32 index = 0;
    Status status = s.controller.add_sound_zone({Vec3{floor.x, floor.y + half.y, floor.z}, half}, std::nullopt, 1.f, &index);
    if (status.ok()) {
        s.controller.clear_selection();
        g_card.selected = index;
        g_card.buffered.reset();
        g_card.refusal.clear();
        if (new_layout()) open_map_section(s, "sound");
    }
    return status;
}

void draw_sound_zone_outlines(ImDrawList* draw, const std::function<std::optional<ImVec2>(const Vec3&)>& to_screen) {
    if (ImGui::GetFrameCount() - g_card.shown_frame > 1 || !g_card.zones) return;
    for (u32 i = 0; i < g_card.zones->volumes.size(); ++i) {
        const ImU32 colour = g_card.selected == i ? tok::accent : (tok::accent & ~IM_COL32_A_MASK) | (110u << IM_COL32_A_SHIFT);
        for (const codecs::SoundVolumeHull& hull : g_card.zones->volumes[i].hulls) {
            const Vec3& lo = hull.bounds.min;
            const Vec3& hi = hull.bounds.max;
            std::optional<ImVec2> corner[8];
            for (int c = 0; c < 8; ++c) corner[c] = to_screen(Vec3{c & 1 ? hi.x : lo.x, c & 2 ? hi.y : lo.y, c & 4 ? hi.z : lo.z});
            for (int c = 0; c < 8; ++c) {
                for (const int bit : {1, 2, 4}) {
                    if ((c & bit) == 0 && corner[c] && corner[c | bit]) draw->AddLine(*corner[c], *corner[c | bit], colour, 1.5f);
                }
            }
        }
    }
}

}  // namespace echo::shell

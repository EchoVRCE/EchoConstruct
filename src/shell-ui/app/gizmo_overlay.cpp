#include <string_view>
#include "sound_zones_card.hpp"
#include "gizmo_overlay.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <ostream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <echo/renderer/affine.hpp>
#include <echo/renderer/live_scene.hpp>
#include <ui/handle_math.hpp>
#include <ui/script_points_overlay.hpp>
#include <ui/canvas_rows.hpp>
#include <ui/gizmo_layout.hpp>
#include <ui/gizmo_style.hpp>
#include <ui/audio_parts.hpp>
#include <ui/particle_parts.hpp>
#include <ui/inspect_setup.hpp>
#include <ui/transform_gesture.hpp>
#include <ui/vis_zone_gizmos.hpp>
#include <ui/views.hpp>

#include "hierarchy_state.hpp"
#include "light_overlay.hpp"
#include "panels.hpp"
#include "ui_mode.hpp"
#include "viewport_tools.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

using ui::GizmoCategory;
using ui::GizmoItem;
using ui::GizmoMark;

constexpr u32         kNone = 0xFFFFFFFFu;
constexpr f32         kRepeatClickPx = 3.f;      // §5.5: the same pixel again (<= 3 px, <= 1 s) cycles
constexpr double      kRepeatClickSeconds = 1.0;
constexpr std::size_t kTooltipMembers = 12;
constexpr std::size_t kMaxSelectedLabels = 16;
constexpr u32         kLabelsAllLimit = 2000;    // §5.6: All switches itself off above this many visible items
constexpr std::size_t kFilterFrom = 20;          // the pick list grows a filter box past this many members
constexpr ImU32       kPipHudColour = IM_COL32(255, 176, 32, 255);
constexpr ImU32       kPipWarningColour = IM_COL32(239, 68, 68, 255);
constexpr ImU32       kPipLightColour = IM_COL32(255, 240, 176, 255);

constexpr std::array<const char*, ui::kGizmoCategoryCount> kCategoryNames = {
    "Gameplay", "Lights", "UI", "Volumes", "Cameras", "Effects", "Sound", "Decals", "Logic", "Navigation", "Helpers", "Other"};

struct Overlay {
    const ui::EditorController* subscribed_to{};
    u64                         generation{~0ull};
    bool                        model_built{};
    bool                        snapshot_stock{true};   // the next rebuild records the opened level's nodeids
    bool                        items_stale{};          // an edit added, removed or reclassified an item
    ui::GizmoModel              model;
    std::unordered_set<u64>     stock_nodeids;
    bool                        have_stock{};
    std::unordered_set<u32>     touched;
    std::vector<ActorId>        moved;                  // dropped since the model was last brought up to date
    std::vector<u64>            docking_actors;
    const model::CarriedSet*    docking_of{};
    std::size_t                 docking_files{~std::size_t{0}};
    std::unordered_map<u32, u32> item_of_actor;   // ActorId value -> its icon item
    std::vector<std::string>     readable_labels; // per item; non-empty replaces a bare-nodeid label
    std::vector<ui::AudioRange>  audio_ranges;    // of every sound object

    std::vector<u8>  flags;
    ui::GizmoLayout  layout;
    bool             drawn{};
    std::optional<ActorId> hovered_actor;   // the object whose icon the pointer is over, last drawn frame
    std::vector<LightId>   lights_behind;
    ImVec2           origin{}, image{};
    std::vector<u32> under;

    std::vector<u32> pick_items;   // the open pick list's members (item indices)
    bool             open_pick_list{};
    ImVec2           pick_at{};
    char             filter[64]{};
    std::unordered_map<u32, ImVec2> pick_rows;   // ActorId value -> row centre last frame

    ImVec2 last_click{-1e9f, -1e9f};
    double last_click_time{-10.0};
    u32    last_badge{kNone};
    u32    cycle{};

    int             game_ui_applied{-1};
    u64             occlusion_serial{};
    GizmoFrameStats stats;
};
Overlay g_overlay;

f32 icon_scale(const Shell& s) { return std::clamp(s.settings.gizmo_size, 0.75f, 1.5f); }

ImU32 with_alpha(u32 rgba, f32 alpha) {
    const f32 a = static_cast<f32>(rgba >> 24) * std::clamp(alpha, 0.f, 1.f);
    return (rgba & 0x00FFFFFFu) | (static_cast<ImU32>(a) << 24);
}

void refresh_docking(Shell& s) {
    const model::CarriedSet& carried = s.session().carried();
    if (g_overlay.docking_of == &carried && g_overlay.docking_files == carried.files.size()) return;
    g_overlay.docking_of = &carried;
    g_overlay.docking_files = carried.files.size();
    const std::filesystem::path corpus = s.settings.corpus;
    g_overlay.docking_actors = ui::carried_view_docking_actors(carried, [&](const model::CarriedFile& file, std::vector<u8>& out) {
        std::ifstream in(corpus / file.locator, std::ios::binary);
        out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        return !out.empty();
    });
}

// True when `label` is the gizmo model's default label for `nodeid`: 0x and the id's hex digits.
bool is_nodeid_label(std::string_view label, u64 nodeid) {
    if (!label.starts_with("0x")) return false;
    u64         shown = 0;
    const char* end = label.data() + label.size();
    const auto [ptr, ec] = std::from_chars(label.data() + 2, end, shown, 16);
    return ec == std::errc{} && ptr == end && shown == nodeid;
}

// A nameless actor's model label is its nodeid in hex, which reads as noise on a chip. The Hierarchy's
// recovered name replaces it; with none recovered the category says what the icon is.
void refresh_readable_labels(const model::Document& doc, const ui::NameTable& names) {
    std::unordered_map<u32, const model::Actor*> actor_of_id;
    actor_of_id.reserve(doc.actors.size());
    for (const model::Actor& a : doc.actors) actor_of_id.emplace(static_cast<u32>(a.id), &a);
    const auto items = g_overlay.model.items();
    g_overlay.readable_labels.assign(items.size(), {});
    for (u32 i = 0; i < items.size(); ++i) {
        if (items[i].ref.type != ui::GizmoRef::Type::Actor) continue;
        const auto found = actor_of_id.find(items[i].ref.value);
        if (found == actor_of_id.end()) continue;
        const model::Actor& actor = *found->second;
        if (items[i].component != GizmoItem::kNone) {
            const std::string owner = ui::actor_label(actor, names);
            g_overlay.readable_labels[i] = g_overlay.model.label(items[i]) + " (" + owner + ")";
            continue;
        }
        if (!actor.name.empty()) continue;
        if (!is_nodeid_label(g_overlay.model.label(items[i]), static_cast<u64>(actor.nodeid))) continue;
        ui::ActorLabel recovered = ui::actor_label_of(actor, names);
        g_overlay.readable_labels[i] = recovered.source != ui::LabelSource::Hash
                                           ? std::move(recovered.text)
                                           : std::string(kCategoryNames[static_cast<std::size_t>(items[i].category)]);
    }
}

void refresh(Shell& s) {
    ui::EditorController& c = s.controller;
    if (g_overlay.subscribed_to != &c) {
        c.subscribe([](std::span<const model::SceneDelta> deltas) {
            for (const model::SceneDelta& d : deltas) {
                switch (d.kind) {
                    case model::DeltaKind::Reset:
                        g_overlay.touched.clear();
                        g_overlay.snapshot_stock = true;
                        g_overlay.items_stale = true;
                        break;
                    case model::DeltaKind::ActorAdded:
                    case model::DeltaKind::ComponentChanged:
                        g_overlay.touched.insert(static_cast<u32>(d.actor));
                        g_overlay.items_stale = true;
                        break;
                    case model::DeltaKind::TransformChanged:
                        g_overlay.touched.insert(static_cast<u32>(d.actor));
                        g_overlay.moved.push_back(d.actor);
                        break;
                    case model::DeltaKind::ActorRemoved:
                    case model::DeltaKind::LightChanged:
                    case model::DeltaKind::LevelChanged: g_overlay.items_stale = true; break;
                    case model::DeltaKind::SlotsShifted:   // the overlay draws no slot
                    default: break;
                }
            }
        });
        g_overlay.subscribed_to = &c;
    }
    if (g_overlay.model_built && !g_overlay.items_stale && c.document_generation() == g_overlay.generation) {
        // a value dragged in Details writes every frame; the outlines follow once the button is up
        if (g_overlay.moved.empty() || ImGui::IsMouseDown(ImGuiMouseButton_Left)) return;
        const std::vector<ActorId> moved = std::exchange(g_overlay.moved, {});
        if (g_overlay.model.follow_moved(s.session().document(), moved)) {
            refresh_gizmo_wire_sources(s.session().document());
            return;
        }
    }
    g_overlay.moved.clear();
    g_overlay.generation = c.document_generation();
    g_overlay.items_stale = false;
    const model::Document& doc = s.session().document();
    // Q7: the Document records no source level. The level as opened is the stock set: exact for a stock open;
    // a project's earlier-session objects then count as stock and take the normal declutter.
    if (g_overlay.snapshot_stock && !s.session().edited()) {
        g_overlay.stock_nodeids.clear();
        for (const model::Actor& a : doc.actors) g_overlay.stock_nodeids.insert(static_cast<u64>(a.nodeid));
        g_overlay.have_stock = true;
        g_overlay.snapshot_stock = false;
    }
    refresh_docking(s);
    ui::CanvasRowsInputs canvas_inputs;
    canvas_inputs.view_docking_actors = g_overlay.docking_actors;
    const ui::CanvasRowSet canvases = ui::canvas_rows(doc, canvas_inputs);
    g_overlay.model.rebuild({&doc, &s.renderer->live_scene().scene(), &canvases,
                             g_overlay.have_stock ? &g_overlay.stock_nodeids : nullptr, &g_overlay.touched});
    g_overlay.model_built = true;
    refresh_gizmo_wire_sources(doc);
    ui::audio_ranges(doc, g_overlay.audio_ranges);
    g_overlay.item_of_actor.clear();
    const auto items = g_overlay.model.items();
    refresh_readable_labels(doc, s.session().names());
    for (u32 i = 0; i < items.size(); ++i) {
        if (ui::gizmo_draws_icon(items[i]) && items[i].component == GizmoItem::kNone) g_overlay.item_of_actor.try_emplace(items[i].ref.value, i);
    }
    g_overlay.pick_items.clear();
}

ActorId actor_of(u32 item) { return static_cast<ActorId>(g_overlay.model.items()[item].ref.value); }

std::string chip_text(u32 item) {
    const GizmoItem& it = g_overlay.model.items()[item];
    std::string text = g_overlay.readable_labels[item].empty() ? g_overlay.model.label(it) : g_overlay.readable_labels[item];
    const std::string value = g_overlay.model.value(it);
    if (!value.empty()) text += "  \xC2\xB7  " + value;
    return text;
}

ImVec2 chip_size(const std::string& text) {
    ImFont* font = fonts().status ? fonts().status : ImGui::GetFont();
    const ImVec2 t = font->CalcTextSizeA(font->FontSize, FLT_MAX, 0.f, text.c_str());
    return ImVec2(t.x + px(12.f), t.y + px(6.f));
}

void draw_chip(ImDrawList* draw, ImVec2 at, const std::string& text, f32 alpha) {
    ImFont*      font = fonts().status ? fonts().status : ImGui::GetFont();
    const ImVec2 size = chip_size(text);
    draw->AddRectFilled(at, ImVec2(at.x + size.x, at.y + size.y), with_alpha((tok::bg_base & 0x00FFFFFFu) | 0xD8000000u, alpha), px(4.f));
    kit::AddText(draw, font, font->FontSize, ImVec2(at.x + px(6.f), at.y + px(3.f)), with_alpha(tok::text, alpha), kit::gated_text(text.c_str()));
}

ImVec2 chip_origin(const GizmoMark& mark, const std::string& text) {
    return ImVec2(g_overlay.origin.x + mark.x + mark.radius + px(4.f),
                  g_overlay.origin.y + mark.y - chip_size(text).y * 0.5f);
}

void draw_glyph(ImDrawList* draw, ImVec2 centre, const GizmoItem& item, f32 scale, ImU32 colour) {
    const bool primary = item.tier == ui::GizmoTier::Primary;
    ImFont*    font = primary ? (scale > 1.25f && fonts().gizmo_large ? fonts().gizmo_large : fonts().gizmo) : fonts().status;
    if (font == nullptr) font = ImGui::GetFont();
    const f32    size = px(primary ? 18.f : 13.f) * scale;
    const char*  glyph = ui::gizmo_style(item.kind).icon;
    const ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.f, glyph);
    kit::AddText(draw, font, size, ImVec2(std::floor(centre.x - extent.x * 0.5f), std::floor(centre.y - extent.y * 0.5f)), colour, kit::text(glyph));
}

void draw_mark(ImDrawList* draw, const GizmoMark& mark, bool hovered, f32 scale) {
    const GizmoItem& item = g_overlay.model.items()[mark.anchor];
    const ImVec2     c(g_overlay.origin.x + mark.x, g_overlay.origin.y + mark.y);
    const f32        alpha = hovered ? std::max(mark.alpha, 0.5f) : mark.alpha;
    const ImU32      plate = with_alpha((tok::bg_base & 0x00FFFFFFu) | 0xC8000000u, alpha);
    if (mark.count > 1) {   // the "stack": two plates behind the anchor's
        const f32 step = px(3.f) * scale;
        draw->AddCircleFilled(ImVec2(c.x + 2.f * step, c.y - 2.f * step), mark.radius, with_alpha(0x80000000u | (tok::bg_raised & 0x00FFFFFFu), alpha));
        draw->AddCircleFilled(ImVec2(c.x + step, c.y - step), mark.radius, with_alpha(0xB0000000u | (tok::bg_raised & 0x00FFFFFFu), alpha));
    }
    draw->AddCircleFilled(c, mark.radius, plate);
    draw_glyph(draw, c, item, scale, with_alpha(item.tint, alpha));
    if (mark.selected || hovered) draw->AddCircle(c, mark.radius + px(1.f), mark.selected ? tok::accent : with_alpha(tok::text, alpha), 0, px(1.5f));

    f32 pip_x = c.x + mark.radius * 0.8f;
    const f32 pip_y = c.y - mark.radius * 0.8f;
    for (const auto& [bit, colour] : {std::pair{ui::kPipHud, kPipHudColour}, std::pair{ui::kPipWarning, kPipWarningColour},
                                      std::pair{ui::kPipLights, kPipLightColour}}) {
        if ((item.pips & bit) == 0) continue;
        draw->AddCircleFilled(ImVec2(pip_x, pip_y), px(3.f) * scale, with_alpha(colour, alpha));
        pip_x -= px(7.f) * scale;
    }
    if (mark.count > 1) {
        char count[8];
        std::snprintf(count, sizeof count, mark.count > 99 ? "99+" : "%u", mark.count);
        ImFont*      font = fonts().status ? fonts().status : ImGui::GetFont();
        const f32    size = font->FontSize * std::min(scale, 1.2f);
        const ImVec2 t = font->CalcTextSizeA(size, FLT_MAX, 0.f, count);
        const ImVec2 lo(c.x + mark.radius * 0.35f, c.y + mark.radius * 0.2f);
        const ImVec2 hi(lo.x + t.x + px(6.f), lo.y + t.y + px(1.f));
        draw->AddRectFilled(lo, hi, with_alpha(tok::accent, alpha), (hi.y - lo.y) * 0.5f);
        kit::AddText(draw, font, size, ImVec2(lo.x + px(3.f), lo.y), with_alpha(0xFFFFFFFFu, alpha), kit::text(count));
    }
}

void member_tooltip(const GizmoMark& mark) {
    ImGui::BeginTooltip();
    const std::size_t shown = std::min<std::size_t>(mark.count, kTooltipMembers);
    for (std::size_t k = 0; k < shown; ++k) {
        const u32 item = g_overlay.layout.members[mark.first + k];
        kit::Text(kit::format("%s  %s", ui::gizmo_style(g_overlay.model.items()[item].kind).icon, chip_text(item).c_str()));
    }
    if (mark.count > shown) kit::TextDisabled(kit::format("+%u more", static_cast<unsigned>(mark.count - shown)));
    kit::TextDisabled("Click for the list, double-click to frame them");
    ImGui::EndTooltip();
}

void singleton_tooltip(u32 item) {
    const GizmoItem& it = g_overlay.model.items()[item];
    if (it.pips == ui::kPipNone) return;
    ImGui::BeginTooltip();
    if ((it.pips & ui::kPipHud) != 0) kit::Text(kit::format("HUD screens: %u", static_cast<unsigned>(it.pip_count)));
    if ((it.pips & ui::kPipLights) != 0) kit::Text(kit::format("Lights on this object: %u", static_cast<unsigned>(it.pip_count)));
    if ((it.pips & ui::kPipWarning) != 0) kit::TextUnformatted("Has a problem: see Check map");
    ImGui::EndTooltip();
}

void draw_labels(ImDrawList* draw, const Shell& s, std::optional<u32> hovered_mark) {
    const ui::GizmoLayout& layout = g_overlay.layout;
    g_overlay.stats.labels = 0;
    if (s.settings.gizmo_labels == GizmoLabels::Off) return;
    if (s.settings.gizmo_labels == GizmoLabels::All && layout.survivors <= kLabelsAllLimit) {
        std::vector<u32> order;
        for (u32 m = 0; m < layout.marks.size(); ++m) {
            if (layout.marks[m].count == 1 && layout.marks[m].alpha >= 0.5f && hovered_mark != m) order.push_back(m);
        }
        const auto items = g_overlay.model.items();
        std::sort(order.begin(), order.end(), [&](u32 a, u32 b) { return items[layout.marks[a].anchor].priority > items[layout.marks[b].anchor].priority; });
        std::vector<std::string> texts(order.size());
        std::vector<ui::LabelBox> boxes;
        boxes.reserve(order.size());
        for (u32 k = 0; k < order.size(); ++k) {
            const GizmoMark& mark = layout.marks[order[k]];
            texts[k] = chip_text(mark.anchor);
            const ImVec2 at = chip_origin(mark, texts[k]);
            const ImVec2 size = chip_size(texts[k]);
            boxes.push_back({at.x, at.y, at.x + size.x, at.y + size.y, k});
        }
        std::vector<u32> placed;
        ui::place_labels(boxes, placed);
        for (const u32 k : placed) {
            draw_chip(draw, ImVec2(boxes[k].x0, boxes[k].y0), texts[k], layout.marks[order[k]].alpha);
            ++g_overlay.stats.labels;
        }
    } else {
        std::size_t labelled = 0;
        for (u32 m = 0; m < layout.marks.size() && labelled < kMaxSelectedLabels; ++m) {
            const GizmoMark& mark = layout.marks[m];
            if (!mark.selected || hovered_mark == m) continue;
            const std::string text = chip_text(mark.anchor);
            draw_chip(draw, chip_origin(mark, text), text, 1.f);
            ++labelled;
            ++g_overlay.stats.labels;
        }
    }
    if (hovered_mark && layout.marks[*hovered_mark].count == 1) {
        const GizmoMark& mark = layout.marks[*hovered_mark];
        const std::string text = chip_text(mark.anchor);
        draw_chip(draw, chip_origin(mark, text), text, 1.f);
        ++g_overlay.stats.labels;
    }
}

void frame_items(Shell& s, std::span<const u32> items) {
    if (items.empty()) return;
    Aabb box{{1e30f, 1e30f, 1e30f}, {-1e30f, -1e30f, -1e30f}};
    for (const u32 i : items) {
        const Vec3 p = g_overlay.layout.positions[i];
        box.lo = {std::min(box.lo.x, p.x - 1.f), std::min(box.lo.y, p.y - 1.f), std::min(box.lo.z, p.z - 1.f)};
        box.hi = {std::max(box.hi.x, p.x + 1.f), std::max(box.hi.y, p.y + 1.f), std::max(box.hi.z, p.z + 1.f)};
    }
    ViewportView& v = s.viewport;
    const f32 aspect = v.want_height != 0 ? static_cast<f32>(v.want_width) / static_cast<f32>(v.want_height) : 16.f / 9.f;
    v.camera.frame(box, aspect);
    const Vec3 centre{(box.lo.x + box.hi.x) * 0.5f, (box.lo.y + box.hi.y) * 0.5f, (box.lo.z + box.hi.z) * 0.5f};
    v.orbit_distance = std::max(render::vec3_length(render::vec3_sub(centre, v.camera.eye)), 0.5f);
}

void select_items(Shell& s, std::span<const u32> items, ui::SelectMode mode) {
    // A plain click on a part icon opens that row's card, as an Alt-click on a mesh part does.
    if (items.size() == 1 && mode == ui::SelectMode::Replace) {
        const GizmoItem& item = g_overlay.model.items()[items.front()];
        if (item.component != GizmoItem::kNone) {
            s.controller.select_scene_object(ui::SceneObjectRef{ui::SceneObjectRef::Type::StaticStrip, item.component, item.ref.value});
            return;
        }
    }
    std::vector<ActorId> ids;
    ids.reserve(items.size());
    for (const u32 i : items) ids.push_back(actor_of(i));
    s.controller.select(ids, mode);
}

bool env_forces_game_ui_off() {
    char        value[4]{};
    std::size_t length = 0;
    return getenv_s(&length, value, sizeof value, "ECHO_NO_GAME_UI") == 0 && length == 2 && value[0] == '1';
}

const char* labels_key(GizmoLabels labels) {
    switch (labels) {
        case GizmoLabels::HoverAndSelection: return "hover";
        case GizmoLabels::All: return "all";
        case GizmoLabels::Off: return "off";
    }
    return "hover";
}

std::optional<f32> parse_float(std::string_view value) {
    f32 out = 0.f;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), out);
    if (error != std::errc{} || end != value.data() + value.size() || !std::isfinite(out)) return std::nullopt;
    return out;
}

}  // namespace

// On the scale of the old Gizmo distance setting.
constexpr f32 kNearIconsDistance = 0.3f;
constexpr f32 kAllIconsDistance = 4.f;

namespace {

// The new layout's icons while View options > All icons is off: what a mapper places and edits that has no body to click.
bool shown_by_default(const GizmoItem& item) {
    if (item.light != GizmoItem::kNone || item.component != GizmoItem::kNone) return false;   // draw_light_icons has the lights
    if (item.owner_placed) return true;
    switch (item.kind) {
        case ui::GizmoKind::SpawnPoint:
        case ui::GizmoKind::Goal:
        case ui::GizmoKind::KillVolume:
        case ui::GizmoKind::CaptureVolume:
        case ui::GizmoKind::VolumeQuery:
        case ui::GizmoKind::Checkpoint:
        case ui::GizmoKind::Sound:
        case ui::GizmoKind::AmbientSound: return true;
        default: return false;
    }
}

// The lights near enough to have an icon ask for their depth test with the icons.
void probe_lights(Vec3 eye) {
    const auto items = g_overlay.model.items();
    for (u32 i = 0; i < items.size(); ++i) {
        if (items[i].light == GizmoItem::kNone) continue;
        const Vec3 at = items[i].position;
        if (std::hypot(at.x - eye.x, at.y - eye.y, at.z - eye.z) > kLightIconRange) continue;
        g_overlay.layout.positions[i] = at;
        g_overlay.layout.to_probe.push_back(i);
    }
}

void note_lights_behind(const model::Document& doc, std::span<const u8> behind) {
    g_overlay.lights_behind.clear();
    const auto items = g_overlay.model.items();
    const auto lights = g_overlay.model.lights();
    for (u32 i = 0; i < items.size() && i < behind.size(); ++i) {
        if (behind[i] == 0 || items[i].light == GizmoItem::kNone) continue;
        if (const u32 row = lights[items[i].light].row; row < doc.lights.size()) g_overlay.lights_behind.push_back(doc.lights[row].id);
    }
}

}  // namespace

bool light_behind(LightId id) { return std::ranges::find(g_overlay.lights_behind, id) != g_overlay.lights_behind.end(); }

void draw_gizmo_icons(Shell& s, ImVec2 origin, ImVec2 image) {
    const auto started = std::chrono::steady_clock::now();
    g_overlay.drawn = false;
    g_overlay.origin = origin;
    g_overlay.image = image;
    if (s.renderer && game_ui_on(s) != (g_overlay.game_ui_applied == 1)) {
        g_overlay.game_ui_applied = game_ui_on(s) ? 1 : 0;
        s.renderer->set_game_ui(g_overlay.game_ui_applied == 1);
    }
    if (s.renderer && !s.session().is_open()) clear_gizmo_wires(*s.renderer);
    if (!s.renderer || !s.session().is_open() || in_game_view(s) || (viewport_layers(s) & render::kViewMarkers) == 0) return;
    if (image.x < 1.f || image.y < 1.f) return;
    refresh(s);

    const auto items = g_overlay.model.items();
    g_overlay.flags.assign(items.size(), 0);
    for (u32 i = 0; i < items.size(); ++i) {
        if (ui::gizmo_draws_icon(items[i]) && actor_hidden(s, static_cast<ActorId>(items[i].ref.value))) g_overlay.flags[i] = ui::kGizmoHidden;
    }
    for (const ActorId id : s.controller.selection().actors()) {
        const auto at = g_overlay.item_of_actor.find(static_cast<u32>(id));
        if (at != g_overlay.item_of_actor.end()) g_overlay.flags[at->second] |= ui::kGizmoSelected;
    }
    const std::optional<ui::SceneObjectRef> part = s.controller.scene_object();
    for (u32 i = 0; i < items.size(); ++i) {
        if (items[i].component == GizmoItem::kNone) continue;
        const ActorId owner = static_cast<ActorId>(items[i].ref.value);
        const bool picked = part && part->type == ui::SceneObjectRef::Type::StaticStrip && part->key == items[i].ref.value
                            && part->index == items[i].component;
        if (picked || s.controller.selection().contains(owner)) g_overlay.flags[i] |= ui::kGizmoSelected;
    }

    const bool few_icons = new_layout() && !s.settings.all_icons;
    if (few_icons) {
        const std::span<const u8> behind = icons_behind(g_overlay.model, *s.renderer);
        for (u32 i = 0; i < items.size(); ++i) {
            u8& flags = g_overlay.flags[i];
            if (!shown_by_default(items[i]) && (flags & ui::kGizmoSelected) == 0) flags |= ui::kGizmoHidden;
            if (i < behind.size() && behind[i] != 0) flags |= ui::kGizmoBehind;
        }
        note_lights_behind(s.session().document(), behind);
    } else {
        g_overlay.lights_behind.clear();
    }

    const f32 scale = icon_scale(s);
    ui::GizmoLayoutParams p;
    p.own_fade = few_icons;
    p.view_proj = s.viewport.camera.view_proj(image.x / image.y);
    p.eye = s.viewport.camera.eye;
    p.width = image.x;
    p.height = image.y;
    p.px = px(1.f) * scale;
    p.distance = std::clamp(s.settings.gizmo_distance, 0.5f, 4.f);
    const f32 wire_distance = p.distance;
    if (new_layout()) p.distance *= s.settings.all_icons ? kAllIconsDistance : kNearIconsDistance;
    p.categories = s.settings.gizmo_categories;
    ui::layout_gizmos(g_overlay.model, &s.renderer->live_scene().scene(), g_overlay.flags, p, g_overlay.layout);
    g_overlay.drawn = true;
    if (few_icons) probe_lights(p.eye);
    GizmoOverlayFrame occlusion_frame{items, g_overlay.layout.alpha, g_overlay.layout.positions, ++g_overlay.occlusion_serial, &g_overlay.model, {},
                                      g_overlay.layout.to_probe};
    if (!few_icons) apply_icon_occlusion(occlusion_frame, *s.renderer);
    request_icon_occlusion(occlusion_frame, *s.renderer);
    for (GizmoMark& mark : g_overlay.layout.marks) {
        mark.alpha = g_overlay.layout.alpha[mark.anchor];
        if (mark.selected) mark.alpha = std::max(mark.alpha, 0.5f);
    }
    const ui::GizmoLayout& layout = g_overlay.layout;

    std::optional<u32> hovered;
    const ImGuiIO& io = ImGui::GetIO();
    const ImVec2   mouse(io.MousePos.x - origin.x, io.MousePos.y - origin.y);
    const bool     pointer_free = ImGui::IsWindowHovered() && !s.viewport.flying && !gizmo_hot() && !ImGui::IsPopupOpen("##gizmo_pick_list");
    if (pointer_free && mouse.x >= 0.f && mouse.y >= 0.f && mouse.x < image.x && mouse.y < image.y) {
        ui::gizmo_marks_under(layout, mouse.x, mouse.y, px(1.f), g_overlay.under);
        if (!g_overlay.under.empty()) hovered = g_overlay.under.front();
    }

    std::vector<ui::GizmoRef> selected_refs;
    if (const auto object = s.controller.scene_object(); object && object->type == ui::SceneObjectRef::Type::ShapeGroup) {
        selected_refs.push_back({ui::GizmoRef::Type::ShapeGroup, object->index, object->key});
    }
    std::optional<ui::GizmoRef> hovered_ref;
    if (hovered && layout.marks[*hovered].count == 1) hovered_ref = items[layout.marks[*hovered].anchor].ref;
    g_overlay.hovered_actor.reset();
    if (hovered_ref && hovered_ref->type == ui::GizmoRef::Type::Actor) g_overlay.hovered_actor = static_cast<ActorId>(hovered_ref->value);
    const GizmoOverlayFrame wire_frame{items, {}, {}, 0, &g_overlay.model,
                                       {selected_refs, s.controller.selection().actors(), hovered_ref, s.settings.gizmo_categories,
                                        !new_layout() || s.settings.all_zones}};
    s.renderer->set_gizmo_wire_fade(ui::kWireFadeStartMetres * wire_distance, ui::kWireFadeEndMetres * wire_distance);
    publish_gizmo_wires(wire_frame, *s.renderer);

    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->PushClipRect(origin, ImVec2(origin.x + image.x, origin.y + image.y), true);
    u32 badges = 0;
    for (u32 m = 0; m < layout.marks.size(); ++m) {
        draw_mark(draw, layout.marks[m], hovered == m, scale);
        badges += layout.marks[m].count > 1;
    }
    draw_labels(draw, s, hovered);
    draw->PopClipRect();
    if (hovered) {
        const GizmoMark& mark = layout.marks[*hovered];
        if (mark.count > 1) member_tooltip(mark);
        else singleton_tooltip(mark.anchor);
    }

    g_overlay.stats.items = static_cast<u32>(items.size());
    g_overlay.stats.survivors = layout.survivors;
    g_overlay.stats.marks = static_cast<u32>(layout.marks.size());
    g_overlay.stats.badges = badges;
    g_overlay.stats.cpu_ms = std::chrono::duration<f32, std::milli>(std::chrono::steady_clock::now() - started).count();
}

bool pick_gizmo_icon(Shell& s, ImVec2 origin) {
    if (!g_overlay.drawn) return false;
    const ImGuiIO& io = ImGui::GetIO();
    const ImVec2   at(io.MousePos.x - origin.x, io.MousePos.y - origin.y);
    ui::gizmo_marks_under(g_overlay.layout, at.x, at.y, px(1.f), g_overlay.under);
    std::erase_if(g_overlay.under, [&](u32 m) { return pick_blocked(s, actor_of(g_overlay.layout.marks[m].anchor)); });
    if (g_overlay.under.empty()) {
        g_overlay.last_click_time = -10.0;
        return false;
    }
    const double now = ImGui::GetTime();
    const f32    moved = std::hypot(at.x - g_overlay.last_click.x, at.y - g_overlay.last_click.y);
    const bool   repeat = moved <= px(kRepeatClickPx) && now - g_overlay.last_click_time <= kRepeatClickSeconds;
    const bool   double_click = moved <= px(kRepeatClickPx) && now - g_overlay.last_click_time <= io.MouseDoubleClickTime;
    g_overlay.cycle = repeat && g_overlay.under.size() > 1 ? (g_overlay.cycle + 1) % static_cast<u32>(g_overlay.under.size()) : 0;
    g_overlay.last_click = at;
    g_overlay.last_click_time = now;

    const GizmoMark& mark = g_overlay.layout.marks[g_overlay.under[g_overlay.cycle]];
    const std::span<const u32> members(g_overlay.layout.members.data() + mark.first, mark.count);
    if (mark.count == 1) {
        g_overlay.last_badge = kNone;
        select_items(s, members, ui::click_select_mode(io.KeyCtrl, io.KeyShift));
        return true;
    }
    if (double_click && g_overlay.under.size() == 1 && g_overlay.last_badge == mark.anchor) {
        g_overlay.pick_items.clear();
        g_overlay.last_badge = kNone;
        frame_items(s, members);
        return true;
    }
    g_overlay.last_badge = mark.anchor;
    g_overlay.pick_items.assign(members.begin(), members.end());
    g_overlay.pick_at = ImVec2(io.MousePos.x + px(16.f), io.MousePos.y + px(8.f));
    g_overlay.filter[0] = '\0';
    g_overlay.open_pick_list = true;
    return true;
}

bool gizmo_icon_under(const Shell& s, ImVec2 origin) {
    if (!g_overlay.drawn) return false;
    const ImGuiIO&            io = ImGui::GetIO();
    decltype(g_overlay.under) under;
    ui::gizmo_marks_under(g_overlay.layout, io.MousePos.x - origin.x, io.MousePos.y - origin.y, px(1.f), under);
    std::erase_if(under, [&](u32 m) { return pick_blocked(s, actor_of(g_overlay.layout.marks[m].anchor)); });
    return !under.empty();
}

std::vector<ActorId> gizmo_part_actors_in_box(const Shell& s, ImVec2 lo, ImVec2 hi) {
    std::vector<ActorId> actors;
    if (!g_overlay.drawn) return actors;
    std::vector<u32> parts;
    ui::gizmo_part_items_in_box(g_overlay.model, g_overlay.layout, lo.x, lo.y, hi.x, hi.y, parts);
    for (const u32 i : parts) {
        const ActorId id = actor_of(i);
        if (!pick_blocked(s, id) && std::find(actors.begin(), actors.end(), id) == actors.end()) actors.push_back(id);
    }
    return actors;
}

std::vector<LightId> gizmo_lights_in_box(const Shell& s, ImVec2 lo, ImVec2 hi) {
    std::vector<LightId> found;
    if (!g_overlay.drawn || !s.controller.session().is_open()) return found;
    const std::vector<model::SceneLight>& rows = s.controller.document().lights;
    const auto items = g_overlay.model.items();
    const auto lights = g_overlay.model.lights();
    for (u32 i = 0; i < items.size() && i < g_overlay.layout.alpha.size(); ++i) {
        const GizmoItem& item = items[i];
        if (item.light == GizmoItem::kNone || item.light >= lights.size() || !(g_overlay.layout.alpha[i] > 0.f)) continue;
        const Vec3& at = g_overlay.layout.screen[i];
        if (at.x < lo.x || at.x > hi.x || at.y < lo.y || at.y > hi.y) continue;
        if (lights[item.light].row < rows.size()) found.push_back(rows[lights[item.light].row].id);
    }
    return found;
}

bool gizmo_pick_skipped(ActorId id) {
    const auto at = g_overlay.item_of_actor.find(static_cast<u32>(id));
    if (!g_overlay.drawn || at == g_overlay.item_of_actor.end() || at->second >= g_overlay.layout.alpha.size()) return false;
    const GizmoItem& item = g_overlay.model.items()[at->second];
    return !item.owner_placed && g_overlay.layout.alpha[at->second] == 0.f;
}

void draw_gizmo_popups(Shell& s) {
    if (std::exchange(g_overlay.open_pick_list, false) && !g_overlay.pick_items.empty()) {
        ImGui::SetNextWindowPos(g_overlay.pick_at);
        ImGui::OpenPopup("##gizmo_pick_list");
    }
    g_overlay.pick_rows.clear();
    if (!ImGui::BeginPopup("##gizmo_pick_list")) return;
    if (ImGui::IsKeyPressed(ImGuiKey_Escape) || g_overlay.pick_items.empty()) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    const auto items = g_overlay.model.items();
    kit::TextDisabled(kit::format("%zu objects here", g_overlay.pick_items.size()));
    if (g_overlay.pick_items.size() > kFilterFrom) {
        ImGui::SetNextItemWidth(px(240.f));
        kit::InputTextWithHint(kit::label("##filter"), "Filter", g_overlay.filter, sizeof g_overlay.filter);
    }
    const std::string_view filter(g_overlay.filter);
    const auto matches = [&](const std::string& text) {
        if (filter.empty()) return true;
        return std::search(text.begin(), text.end(), filter.begin(), filter.end(),
                           [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); })
               != text.end();
    };
    const f32 row_height = ImGui::GetTextLineHeightWithSpacing();
    const f32 list_height = std::min(row_height * static_cast<f32>(g_overlay.pick_items.size()) + px(4.f), px(320.f));
    std::optional<u32> hovered_item;
    if (ImGui::BeginChild("##rows", ImVec2(px(320.f), list_height))) {
        for (const u32 item : g_overlay.pick_items) {
            const std::string text = chip_text(item);
            if (!matches(text)) continue;
            ImGui::PushID(static_cast<int>(item));
            const bool selected = s.controller.selection().contains(actor_of(item));
            const std::string row = std::string(ui::gizmo_style(items[item].kind).icon) + "  " + text;
            if (kit::Selectable(kit::label(row.c_str()), selected)) {
                const ImGuiIO& io = ImGui::GetIO();
                select_items(s, std::span<const u32>(&item, 1), ui::click_select_mode(io.KeyCtrl, io.KeyShift));
                if (!io.KeyCtrl && !io.KeyShift) ImGui::CloseCurrentPopup();
            }
            if (ImGui::IsItemHovered()) hovered_item = item;
            const ImVec2 lo = ImGui::GetItemRectMin();
            const ImVec2 hi = ImGui::GetItemRectMax();
            g_overlay.pick_rows[items[item].ref.value] = ImVec2((lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f);
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
    ImGui::EndPopup();
    if (hovered_item && *hovered_item < g_overlay.layout.screen.size()) {   // where that member stands
        const Vec3   at = g_overlay.layout.screen[*hovered_item];
        const ImVec2 c(g_overlay.origin.x + at.x, g_overlay.origin.y + at.y);
        ImGui::GetForegroundDrawList()->AddCircle(c, px(14.f) * icon_scale(s), tok::accent, 0, px(2.f));
    }
}

const ui::GizmoModel* gizmo_model() { return g_overlay.model_built ? &g_overlay.model : nullptr; }

namespace {

std::string g_zone_refusal;   // the last refused add or delete, shown in the menu until the next one lands

void note_zone_status(const Status& status) {
    g_zone_refusal = !status.ok() && !status.diagnostics().empty() ? status.diagnostics().front().message : std::string();
}

// Around the selected objects, else 12 m in front of the camera.
Obb new_zone_box(Shell& s) {
    std::vector<Vec3> points;
    for (const model::Actor& actor : s.session().document().actors) {
        if (s.controller.selection().contains(actor.id)) points.push_back(actor.transform.pos);
    }
    if (const std::optional<Obb> around = ui::vis_zone_box_around(points, 4.f)) return *around;
    const Vec3 eye = s.viewport.camera.eye, ahead = s.viewport.camera.forward();
    Obb box;
    box.pos = {eye.x + ahead.x * 12.f, eye.y + ahead.y * 12.f, eye.z + ahead.z * 12.f};
    box.half = {5.f, 5.f, 5.f};
    return box;
}

void draw_vis_zone_items(Shell& s) {
    const bool open = s.session().is_open();
    if (bool zones = ui::vis_zones_visible(); kit::MenuItem(kit::label("Visibility zones"), nullptr, zones)) ui::set_vis_zones_visible(!zones);
    if (kit::MenuItem(kit::label("Add visibility zone"), nullptr, false, kit::EnabledIf{open, "why.menu.no_map"})) note_zone_status(ui::add_vis_zone(s.controller, new_zone_box(s)));
    if (kit::MenuItem(kit::label("Delete selected visibility zone"), nullptr, false, kit::EnabledIf{open && ui::selected_vis_zone().has_value(), "why.vis.no_zone"})) {
        note_zone_status(ui::delete_selected_vis_zone(s.controller));
    }
    if (!g_zone_refusal.empty()) kit::TextDisabled(kit::format("Zone edit refused: %s", g_zone_refusal.c_str()));
}

}  // namespace

Obb new_vis_zone_box(Shell& s) { return new_zone_box(s); }

void draw_gizmo_menu(Shell& s) {
    if (!kit::BeginMenu(kit::label("Gizmos"))) return;
    const bool shown = (s.settings.view_layers & render::kViewMarkers) != 0;
    if (kit::MenuItem(kit::label("Show gizmos"), nullptr, shown)) set_view_layer(s, render::kViewMarkers, !shown);
    if (bool points = ui::script_points_visible(); kit::MenuItem(kit::label("Script points"), nullptr, points)) ui::set_script_points_visible(!points);
    draw_vis_zone_items(s);
    ImGui::Separator();
    kit::TextDisabled("Categories (your objects stay visible)");
    const ui::GizmoModel* model = gizmo_model();
    for (std::size_t c = 0; c < ui::kGizmoCategoryCount; ++c) {
        const u32  bit = 1u << c;
        const bool on = (s.settings.gizmo_categories & bit) != 0;
        char label[64];
        std::snprintf(label, sizeof label, "%s (%u)", kCategoryNames[c], model ? model->count(static_cast<GizmoCategory>(c)) : 0u);
        if (kit::MenuItem(kit::gated_label(label), nullptr, on)) set_gizmo_categories(s, s.settings.gizmo_categories ^ bit);
    }
    if (kit::MenuItem(kit::label("Show all"))) set_gizmo_categories(s, ui::kDefaultGizmoCategories);
    if (kit::MenuItem(kit::label("Show none"))) set_gizmo_categories(s, 0);
    if (kit::MenuItem(kit::label("Defaults (all on)"))) set_gizmo_categories(s, ui::kDefaultGizmoCategories);
    ImGui::Separator();
    kit::TextDisabled("Labels");
    for (const auto& [mode, name] : {std::pair{GizmoLabels::HoverAndSelection, "Hover and selection"}, std::pair{GizmoLabels::All, "All"},
                                     std::pair{GizmoLabels::Off, "Off"}}) {
        if (kit::MenuItem(kit::label(name), nullptr, s.settings.gizmo_labels == mode)) set_gizmo_labels(s, mode);
    }
    ImGui::Separator();
    f32 size = s.settings.gizmo_size;
    f32 distance = s.settings.gizmo_distance;
    ImGui::SetNextItemWidth(px(160.f));
    const bool size_changed = kit::SliderFloat(kit::label("Icon size"), &size, 0.75f, 1.5f, "%.2fx");
    const bool size_done = ImGui::IsItemDeactivatedAfterEdit();
    ImGui::SetNextItemWidth(px(160.f));
    const bool distance_changed = kit::SliderFloat(kit::label("Gizmo distance"), &distance, 0.5f, 4.f, "%.2fx");
    const bool distance_done = ImGui::IsItemDeactivatedAfterEdit();
    if (size_changed || distance_changed) {
        s.settings.gizmo_size = size;
        s.settings.gizmo_distance = distance;
    }
    if (size_done || distance_done) set_gizmo_scale(s, s.settings.gizmo_size, s.settings.gizmo_distance);
    ImGui::Separator();
    const bool cubes = (s.settings.view_layers & render::kViewMarkerCubes) != 0;
    if (kit::MenuItem(kit::label("Placeholder cubes"), nullptr, cubes)) set_view_layer(s, render::kViewMarkerCubes, !cubes);
    const bool forced_off = env_forces_game_ui_off();
    if (kit::MenuItem(kit::label("Game UI screens"), nullptr, game_ui_on(s), kit::EnabledIf{!forced_off, "why.menu.game_ui_forced"})) set_game_ui(s, !s.settings.game_ui);
    if (forced_off && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) kit::SetTooltip("ECHO_NO_GAME_UI=1 keeps it off for this run");
    ImGui::EndMenu();
}

bool read_gizmo_setting(Settings& settings, std::string_view key, std::string_view value) {
    if (key == "gizmo_categories") {
        u32 bits = 0;
        const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), bits, 16);
        if (error == std::errc{} && end == value.data() + value.size()) settings.gizmo_categories = bits & ui::kDefaultGizmoCategories;
        return true;
    }
    if (key == "gizmo_labels") {
        for (const GizmoLabels mode : {GizmoLabels::HoverAndSelection, GizmoLabels::All, GizmoLabels::Off}) {
            if (value == labels_key(mode)) settings.gizmo_labels = mode;
        }
        return true;
    }
    if (key == "gizmo_size") {
        if (const std::optional<f32> v = parse_float(value)) settings.gizmo_size = std::clamp(*v, 0.75f, 1.5f);
        return true;
    }
    if (key == "gizmo_distance") {
        if (const std::optional<f32> v = parse_float(value)) settings.gizmo_distance = std::clamp(*v, 0.5f, 4.f);
        return true;
    }
    if (key == "all_icons" || key == "all_zones") {
        (key == "all_icons" ? settings.all_icons : settings.all_zones) = value == "1";
        if (key == "all_zones") settings.zone_layers = settings.all_zones ? kZoneLayers : 0;   // a file from before zone_layers
        return true;
    }
    if (key == "zone_layers") {
        u32 bits = 0;
        const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), bits, 16);
        if (error == std::errc{} && end == value.data() + value.size()) settings.zone_layers = bits & kZoneLayers;
        return true;
    }
    if (key == "game_ui") {
        if (value == "0" || value == "1") settings.game_ui = value == "1";
        return true;
    }
    return false;
}

void write_gizmo_settings(const Settings& settings, std::ostream& out) {
    char categories[16];
    std::snprintf(categories, sizeof categories, "%x", settings.gizmo_categories);
    out << "gizmo_categories=" << categories << "\n";
    out << "gizmo_labels=" << labels_key(settings.gizmo_labels) << "\n";
    out << "gizmo_size=" << settings.gizmo_size << "\n";
    out << "gizmo_distance=" << settings.gizmo_distance << "\n";
    out << "all_icons=" << (settings.all_icons ? 1 : 0) << "\n";
    out << "all_zones=" << (settings.all_zones ? 1 : 0) << "\n";
    char zone_layers[16];
    std::snprintf(zone_layers, sizeof zone_layers, "%x", settings.zone_layers);
    out << "zone_layers=" << zone_layers << "\n";   // after all_zones, which sets them all
    out << "game_ui=" << (settings.game_ui ? 1 : 0) << "\n";
}

bool game_ui_on(const Shell& s) { return s.settings.game_ui && !env_forces_game_ui_off(); }

void set_gizmo_categories(Shell& s, u32 categories) {
    s.settings.gizmo_categories = categories & ui::kDefaultGizmoCategories;
    save_settings(s);
}

void set_all_icons(Shell& s, bool on) {
    s.settings.all_icons = on;
    if (on) s.settings.gizmo_categories = ui::kDefaultGizmoCategories;
    save_settings(s);
    redraw_viewport(s);
}

void set_all_zones(Shell& s, bool on) {
    s.settings.all_zones = on;
    s.settings.zone_layers = on ? kZoneLayers : 0;
    s.settings.gizmo_categories |= 1u << static_cast<u32>(ui::GizmoCategory::Volumes);
    save_settings(s);
    redraw_viewport(s);
}

void set_gizmo_labels(Shell& s, GizmoLabels labels) {
    s.settings.gizmo_labels = labels;
    save_settings(s);
}

void set_gizmo_scale(Shell& s, f32 icon_size, f32 distance) {
    s.settings.gizmo_size = std::clamp(icon_size, 0.75f, 1.5f);
    s.settings.gizmo_distance = std::clamp(distance, 0.5f, 4.f);
    save_settings(s);
}

void set_game_ui(Shell& s, bool on) {
    s.settings.game_ui = on;
    save_settings(s);
}

const GizmoFrameStats& gizmo_frame_stats() { return g_overlay.stats; }

namespace {

ImU32 rgba_colour(u32 rgba) { return IM_COL32((rgba >> 24) & 0xFF, (rgba >> 16) & 0xFF, (rgba >> 8) & 0xFF, rgba & 0xFF); }

}  // namespace

std::optional<ImVec2> to_screen(const render::Mat4& view_proj, const Vec3& p, ImVec2 origin, ImVec2 image) {
    const Vec4 clip = render::mat4_transform(view_proj, {p.x, p.y, p.z, 1.f});
    if (clip.w <= 1e-4f) return std::nullopt;
    return ImVec2(origin.x + (clip.x / clip.w * 0.5f + 0.5f) * image.x, origin.y + (0.5f - clip.y / clip.w * 0.5f) * image.y);
}

namespace {

void dashed_line(ImDrawList* draw, ImVec2 a, ImVec2 b, ImU32 colour) {
    const f32 dx = b.x - a.x, dy = b.y - a.y;
    const f32 len = std::sqrt(dx * dx + dy * dy);
    const f32 dash = px(6), gap = px(4);
    for (f32 t = 0.f; t < len; t += dash + gap) {
        const f32 e = std::min(t + dash, len);
        draw->AddLine(ImVec2(a.x + dx * t / len, a.y + dy * t / len), ImVec2(a.x + dx * e / len, a.y + dy * e / len), colour, px(1.5f));
    }
}

}  // namespace

namespace {

bool selected_or_hovered(const Shell& s, ActorId id) {
    return g_overlay.hovered_actor == id || s.controller.selection().contains(id);
}

// W4-F15a: the range of the selected and the hovered sound objects (audio_parts.hpp), centred on the world pose
// their icon is laid out at; none while the markers are off.
void draw_audio_ranges(Shell& s, ImDrawList* draw, const render::Mat4& view_proj, ImVec2 origin, ImVec2 image) {
    if (!g_overlay.drawn) return;
    constexpr int kSegments = 32;
    static const auto kUnitRings = [] {
        std::array<std::array<Vec3, kSegments + 1>, std::size(ui::inspect::kAudioRingPlanes)> rings{};
        for (std::size_t p = 0; p < rings.size(); ++p)
            for (int i = 0; i <= kSegments; ++i) rings[p][i] = ui::inspect::ring_point({}, {}, 1.f, ui::inspect::kAudioRingPlanes[p], i, kSegments);
        return rings;
    }();
    for (const ui::AudioRange& r : g_overlay.audio_ranges) {
        if (!selected_or_hovered(s, r.actor)) continue;
        const auto item = g_overlay.item_of_actor.find(static_cast<u32>(r.actor));
        if (item == g_overlay.item_of_actor.end() || item->second >= g_overlay.layout.positions.size()) continue;
        const Vec3  centre = g_overlay.layout.positions[item->second];
        const ImU32 colour = rgba_colour(ui::audio_range_colour(r.kind));
        for (const auto& ring : kUnitRings) {
            std::optional<ImVec2> prev;
            for (const Vec3& unit : ring) {
                const std::optional<ImVec2> at = to_screen(
                    view_proj, {centre.x + unit.x * r.radius, centre.y + unit.y * r.radius, centre.z + unit.z * r.radius}, origin, image);
                if (prev && at) draw->AddLine(*prev, *at, colour, px(1.f));
                prev = at;
            }
        }
    }
}

}  // namespace

namespace {

// PARTICLES P7 (TEMPORARY, until the game's particle pipeline draws in the preview): a camera-facing marker at each
// emitter the preview does not draw, tinted by the effect's colour, dashed grey when that is unknown. The selected
// and the hovered objects' markers say why.
void draw_particle_glyphs(Shell& s, ImDrawList* draw, const render::Mat4& view_proj, ImVec2 origin, ImVec2 image) {
    static std::vector<ui::ParticleGlyph>                  glyphs;
    static const model::Document*                          built_doc = nullptr;
    static u64                                             built_edit = ~0ull, built_scene = ~0ull;
    static std::shared_ptr<const importers::EffectCatalog> built_catalog;
    const model::Document&                                 doc = s.session().document();
    std::shared_ptr<const importers::EffectCatalog>        catalog = ui::effect_catalog();
    if (built_doc != &doc || built_edit != s.controller.edit_revision() || built_scene != s.controller.scene_revision()
        || built_catalog != catalog) {
        ui::particle_glyphs(doc, catalog.get(), ui::no_particle_preview, glyphs);
        built_doc = &doc;
        built_edit = s.controller.edit_revision();
        built_scene = s.controller.scene_revision();
        built_catalog = std::move(catalog);
    }
    if (glyphs.empty()) return;
    const Vec3 right = s.viewport.camera.right();
    const bool only_named = new_layout() && !s.settings.all_icons;
    for (const ui::ParticleGlyph& g : glyphs) {
        const bool named = selected_or_hovered(s, g.actor);
        if (only_named && !named) continue;
        const std::optional<ImVec2> at = to_screen(view_proj, g.centre, origin, image);
        const f32 half = g.size_m * 0.5f;
        const std::optional<ImVec2> edge =
            to_screen(view_proj, {g.centre.x + right.x * half, g.centre.y + right.y * half, g.centre.z + right.z * half}, origin, image);
        if (!at || !edge) continue;
        const f32 radius = std::max(std::hypot(edge->x - at->x, edge->y - at->y), px(4));
        ImU32 colour = IM_COL32(150, 150, 150, 230);
        if (g.colour) {
            const auto srgb = [](f32 c) { return static_cast<int>(std::clamp(std::pow(std::max(c, 0.f), 1.f / 2.2f), 0.f, 1.f) * 255.f); };
            colour = IM_COL32(srgb((*g.colour)[0]), srgb((*g.colour)[1]), srgb((*g.colour)[2]), 230);
            draw->AddCircleFilled(*at, radius, (colour & ~IM_COL32_A_MASK) | IM_COL32(0, 0, 0, 70));
            draw->AddCircle(*at, radius, colour, 0, px(1.5f));
        } else {
            constexpr int kDashes = 16;
            for (int i = 0; i < kDashes; ++i) {
                const f32 a0 = 6.2831853f * i / kDashes, a1 = a0 + 6.2831853f * 0.6f / kDashes;
                draw->PathArcTo(*at, radius, a0, a1, 4);
                draw->PathStroke(colour, 0, px(1.5f));
            }
        }
        for (int i = 0; i < 4; ++i) {
            const f32 a = 0.7853982f * i;
            const ImVec2 d(std::cos(a) * radius * 0.6f, std::sin(a) * radius * 0.6f);
            draw->AddLine(ImVec2(at->x - d.x, at->y - d.y), ImVec2(at->x + d.x, at->y + d.y), colour, px(1.f));
        }
        if (!named) continue;
        const std::string label = ui::particle_glyph_label(g);
        const ImVec2 corner(at->x - ImGui::CalcTextSize(label.c_str()).x * 0.5f, at->y + radius + px(4));
        kit::AddText(draw, ImVec2(corner.x + 1, corner.y + 1), IM_COL32(0, 0, 0, 200), kit::text(label.c_str()));
        kit::AddText(draw, corner, tok::text, kit::text(label.c_str()));
    }
}

}  // namespace

void draw_handles(Shell& s, ImVec2 origin, ImVec2 image) {
    const render::Mat4 view_proj = s.viewport.camera.view_proj(image.x / std::max(image.y, 1.f));
    ImDrawList*        draw = ImGui::GetWindowDrawList();
    draw->PushClipRect(origin, ImVec2(origin.x + image.x, origin.y + image.y), true);
    for (const ui::inspect::HandleLine& line : ui::inspect::handle_lines()) {
        const std::optional<ImVec2> a = to_screen(view_proj, line.a, origin, image);
        const std::optional<ImVec2> b = to_screen(view_proj, line.b, origin, image);
        if (!a || !b) continue;
        if (line.dashed) dashed_line(draw, *a, *b, rgba_colour(line.colour_rgba));
        else draw->AddLine(*a, *b, rgba_colour(line.colour_rgba), px(1.5f));
    }
    for (const ui::inspect::HandleDot& dot : ui::inspect::handle_dots()) {
        const std::optional<ImVec2> at = to_screen(view_proj, dot.at, origin, image);
        if (!at) continue;
        draw->AddCircleFilled(*at, px(dot.radius_px), rgba_colour(dot.colour_rgba));
        draw->AddCircle(*at, px(dot.radius_px), IM_COL32(0, 0, 0, 160), 0, px(1));
    }
    for (const ui::inspect::HandleText& text : ui::inspect::handle_texts()) {
        const std::optional<ImVec2> at = to_screen(view_proj, text.at, origin, image);
        if (!at) continue;
        const ImVec2 size = ImGui::CalcTextSize(text.text.data(), text.text.data() + text.text.size());
        const ImVec2 corner(at->x - size.x * 0.5f, at->y - size.y - px(4));
        kit::AddText(draw, ImVec2(corner.x + 1, corner.y + 1), IM_COL32(0, 0, 0, 200), kit::gated_text(text.text.data(), text.text.data() + text.text.size()));
        kit::AddText(draw, corner, rgba_colour(text.colour_rgba), kit::gated_text(text.text.data(), text.text.data() + text.text.size()));
    }
    if (const std::optional<ActorId> from = ui::inspect::pick_origin()) {
        for (const model::Actor& actor : s.session().document().actors) {
            if (actor.id != *from) continue;
            if (const std::optional<ImVec2> at = to_screen(view_proj, actor.transform.pos, origin, image)) {
                dashed_line(draw, *at, ImGui::GetIO().MousePos, tok::text);
            }
        }
    }
    if (s.session().is_open()) draw_audio_ranges(s, draw, view_proj, origin, image);
    if (s.session().is_open()) draw_particle_glyphs(s, draw, view_proj, origin, image);
    if (s.session().is_open()) draw_sound_zone_outlines(draw, [&](const Vec3& p) { return to_screen(view_proj, p, origin, image); });
    draw->PopClipRect();
}

}  // namespace echo::shell

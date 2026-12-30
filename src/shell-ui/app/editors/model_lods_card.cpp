#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include <lucide_icons.h>

#include <echo/importers/palette_index.hpp>
#include <ui/model_lods.hpp>
#include "editor_kit.hpp"
#include "model_lods_card.hpp"

namespace echo::ui::inspect {
using namespace editor_kit;
namespace {

constexpr std::array<u32, kMostLods> kLevelColours{0x4CC38AFF, 0xF2C94CFF, 0xF2994AFF, 0xEB5757FF, 0xBB6BD9FF};   // RGBA

ModelLodEditor                   g_editor;
std::vector<model::ModelLodBand> g_draft;   // the borders while one is dragged or typed
u64                              g_draft_model{};
int                              g_held_border = -1;
std::optional<PreviewedLevel>    g_preview;
int                              g_drawn_frame = -2;

ImU32 level_colour(std::size_t level) {
    const u32 c = kLevelColours[std::min(level, kLevelColours.size() - 1)];
    return IM_COL32(c >> 24, (c >> 16) & 255, (c >> 8) & 255, 255);
}

// Distances span centimetres to kilometres, so the bar is logarithmic.
struct BarScale {
    f32 nearest, farthest;
    explicit BarScale(const std::vector<model::ModelLodBand>& bands) {
        const f32 last = bands.size() > 1 ? bands.back().from : bands.back().to;
        nearest = bands.size() > 1 ? std::max(bands.front().to * 0.25f, 0.01f) : 1.0f;
        farthest = std::max(std::min(bands.back().to, last * 4.0f), nearest * 2.0f);
    }
    f32 place(f32 metres) const { return std::clamp(std::log(std::max(metres, nearest) / nearest) / std::log(farthest / nearest), 0.0f, 1.0f); }
    f32 metres(f32 place) const { return nearest * std::pow(farthest / nearest, std::clamp(place, 0.0f, 1.0f)); }
};

std::string distance_text(f32 metres) {
    char text[32];
    std::snprintf(text, sizeof text, metres < 10.0f ? "%.1f m" : "%.0f m", metres);
    return text;
}

// One segment per level with its triangles; true on the frame a dragged border is let go.
bool draw_bar(std::vector<model::ModelLodBand>& bands, const ModelLods& lods) {
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const f32    width = std::max(ImGui::GetContentRegionAvail().x, 60.0f), height = ImGui::GetFrameHeight() * 1.2f;
    static BarScale held_scale{{{0.0f, 1.0f, 1.0f}}};
    const BarScale  scale = g_held_border >= 0 ? held_scale : BarScale(bands);
    const auto      x_of = [&](f32 metres) { return at.x + scale.place(metres) * width; };
    for (std::size_t i = 0; i < bands.size(); ++i) {
        const f32 x0 = i == 0 ? at.x : x_of(bands[i].from), x1 = i + 1 == bands.size() ? at.x + width : x_of(bands[i].to);
        draw->AddRectFilled({x0 + (i == 0 ? 0.0f : 1.0f), at.y}, {x1, at.y + height}, level_colour(i));
        const std::string count = std::to_string(i < lods.levels.size() ? lods.levels[i].triangles : 0);
        const ImVec2      size = ImGui::CalcTextSize(count.c_str());
        if (size.x + 6.0f < x1 - x0) draw->AddText({(x0 + x1 - size.x) * 0.5f, at.y + (height - size.y) * 0.5f}, IM_COL32(20, 20, 20, 255), count.c_str());
    }
    bool released = false;
    for (std::size_t i = 0; i + 1 < bands.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        ImGui::SetCursorScreenPos({x_of(bands[i].to) - 4.0f, at.y});
        ImGui::InvisibleButton("border", {8.0f, height});
        if (ImGui::IsItemHovered() || ImGui::IsItemActive()) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        if (ImGui::IsItemActivated()) {
            held_scale = BarScale(bands);
            g_held_border = static_cast<int>(i);
        }
        if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 1.0f))
            move_lod_border(bands, i, held_scale.metres((ImGui::GetIO().MousePos.x - at.x) / width));
        if (ImGui::IsItemDeactivated()) {
            g_held_border = -1;
            released = true;
        }
        ImGui::PopID();
    }
    ImGui::SetCursorScreenPos(at);
    ImGui::Dummy({width, height});
    return released;
}

bool same_distances(const std::vector<model::ModelLodBand>& a, const std::vector<model::ModelLodBand>& b) {
    return std::ranges::equal(a, b, [](const auto& x, const auto& y) { return x.from == y.from && x.to == y.to; });
}

// One row per level: its colour, triangles, share and the distance it starts at. True on the frame a distance was typed.
bool draw_rows(std::vector<model::ModelLodBand>& bands, const ModelLods& lods) {
    bool typed = false;
    if (!kit::BeginFields("model_lods")) return false;
    for (std::size_t i = 0; i < bands.size() && i < lods.levels.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        const std::string name = i == 0 ? std::string("Full detail") : "Level " + std::to_string(i + 1);
        kit::FieldLabel(shown_text(name));
        const f32 line = ImGui::GetTextLineHeight();
        const ImVec2 dot = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddRectFilled({dot.x, dot.y + 4.0f}, {dot.x + line * 0.7f, dot.y + 4.0f + line * 0.7f}, level_colour(i), 2.0f);
        ImGui::Dummy({line * 0.7f, line});
        ImGui::SameLine();
        if (i == 0) {
            kit::Text(shown_text(std::to_string(lods.levels[i].triangles) + " triangles, up close"));
        } else {
            f32 from = bands[i].from;
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 5.0f);
            if (kit::InputFloat(kit::label("##from"), &from, 0.0f, 0.0f, "%.1f m", ImGuiInputTextFlags_EnterReturnsTrue)
                || ImGui::IsItemDeactivatedAfterEdit()) {
                move_lod_border(bands, i - 1, from);
                typed = true;
            }
            ImGui::SameLine();
            kit::TextDisabled(shown_text(std::to_string(lods.levels[i].triangles) + " triangles ("
                                         + std::to_string(static_cast<int>(std::lround(lods.levels[i].ratio * 100.0f))) + "%)"));
        }
        ImGui::PopID();
    }
    kit::EndFields();
    return typed;
}

void draw_preview(const ModelLods& lods) {
    kit::Text("Preview");
    ImGui::SameLine();
    if (!kit::BeginSegmented("lod_preview")) return;
    const auto shown = g_preview && g_preview->model == lods.model ? std::optional<u32>(g_preview->level) : std::nullopt;
    if (kit::SegmentButton("Off", !shown)) g_preview.reset();
    for (u32 i = 1; i < lods.levels.size(); ++i)
        if (kit::SegmentButton(shown_text(std::to_string(i + 1)), shown == i)) g_preview = PreviewedLevel{lods.model, i};
    kit::EndSegmented();
}

}  // namespace

bool has_model_lods(const model::Actor& actor) { return importers::static_model_of(actor).has_value(); }

std::optional<PreviewedLevel> previewed_level() {
    if (ImGui::GetFrameCount() > g_drawn_frame + 1) g_preview.reset();
    return g_preview;
}

void draw_model_lods(ActorContext& ctx) {
    const std::optional<u64> model = importers::static_model_of(ctx.actor());
    if (!model) return;
    EditorController& c = ctx.controller();
    g_drawn_frame = ImGui::GetFrameCount();
    g_editor.update(c, *model);
    if (g_preview && g_preview->model != *model) g_preview.reset();

    const ModelLods* lods = g_editor.shown();
    if (lods == nullptr) {
        if (g_editor.messages().empty()) kit::TextDisabled("Reading this model's levels...");
    } else {
        const std::vector<model::ModelLodBand> now = lods->bands();
        const bool editing = g_held_border >= 0 || ImGui::IsAnyItemActive();
        if (g_draft_model != lods->model || g_draft.size() != now.size() || (!editing && !g_editor.working())) g_draft = now;
        g_draft_model = lods->model;

        const bool busy = g_editor.working();
        kit::BeginDisabled(ctx.locked() || busy, ctx.locked() ? UserText("why.object.locked") : UserText("why.lods.working"));
        bool changed = draw_bar(g_draft, *lods);
        changed |= draw_rows(g_draft, *lods);
        if (changed && !same_distances(g_draft, now)) g_editor.ask(c, *model, {LodAsk::Kind::Bands, g_draft});

        if (kit::Button("Make lower levels", kit::Kind::Primary, kit::Size::Sm, "inspector.make_lods")) g_editor.ask(c, *model, {LodAsk::Kind::Defaults, {}});
        if (lods->edited) {
            ImGui::SameLine();
            const UserText label = lods->imported ? UserText("Remove lower levels") : UserText("Use the game's levels");
            if (kit::Button(label, kit::Kind::Secondary, kit::Size::Sm)) g_editor.ask(c, *model, {LodAsk::Kind::Original, {}});
        }
        kit::EndDisabled();
        if (lods->levels.size() > 1) draw_preview(*lods);
        kit::TextDisabled(busy ? UserText("Making the levels...") : UserText("Changes every object that uses this model."));
    }
    for (const Diagnostic& d : g_editor.messages())
        banner(d.severity == Severity::Blocking ? kit::Tone::Error : kit::Tone::Info, user_text(d.message, ctx.names(), &c.document()));
}

namespace {

const ActorSectionRegistration kModelLodsSection{
    {.title = "Detail levels", .icon = ICON_LC_LAYERS, .applies = has_model_lods, .draw = draw_model_lods, .order = 30}};

}  // namespace
}  // namespace echo::ui::inspect

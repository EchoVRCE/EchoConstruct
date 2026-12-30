#include "colour_field.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <string_view>

#include <imgui_internal.h>

#include "panels.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

constexpr NamedColour kObjectColours[] = {
    {"White", {0.95f, 0.95f, 0.95f}}, {"Steel", {0.58f, 0.64f, 0.70f}},  {"Grey", {0.45f, 0.45f, 0.45f}},  {"Black", {0.08f, 0.08f, 0.08f}},
    {"Red", {0.80f, 0.16f, 0.16f}},   {"Orange", {0.95f, 0.50f, 0.13f}}, {"Yellow", {0.95f, 0.80f, 0.20f}}, {"Green", {0.24f, 0.68f, 0.32f}},
    {"Teal", {0.18f, 0.68f, 0.70f}},  {"Blue", {0.18f, 0.44f, 0.90f}},   {"Purple", {0.52f, 0.34f, 0.82f}}, {"Pink", {0.92f, 0.45f, 0.68f}},
};
constexpr NamedColour kLightColours[] = {
    {"White", {1.f, 1.f, 1.f}},       {"Warm white", {1.f, 0.87f, 0.70f}}, {"Cool white", {0.80f, 0.90f, 1.f}}, {"Candle", {1.f, 0.65f, 0.32f}},
    {"Red", {1.f, 0.20f, 0.16f}},     {"Orange", {1.f, 0.50f, 0.12f}},     {"Yellow", {1.f, 0.86f, 0.25f}},     {"Green", {0.28f, 1.f, 0.42f}},
    {"Teal", {0.22f, 0.95f, 0.95f}},  {"Blue", {0.22f, 0.48f, 1.f}},       {"Purple", {0.62f, 0.36f, 1.f}},     {"Pink", {1.f, 0.45f, 0.75f}},
};
constexpr int kColumns = 4;

struct Pick {
    ImGuiID            id{};
    std::optional<Rgb> start;
    Rgb                value{};
};
Pick g_pick;   // a picker drag that has not ended

bool same(const Rgb& a, const Rgb& b) {
    constexpr float kStep = 0.6f / 255.f;
    return std::abs(a.r - b.r) < kStep && std::abs(a.g - b.g) < kStep && std::abs(a.b - b.b) < kStep;
}

const char* name_of(const std::optional<Rgb>& shown, std::span<const NamedColour> names) {
    if (!shown) return "Mixed";
    const auto found = std::ranges::find_if(names, [&](const NamedColour& c) { return same(c.srgb, *shown); });
    return found != names.end() ? found->name : "Own colour";
}

ImU32 screen_colour(const Rgb& c) { return ImGui::GetColorU32(ImVec4(std::min(c.r, 1.f), std::min(c.g, 1.f), std::min(c.b, 1.f), 1.f)); }

// The closed row: a swatch and the colour's name in a frame like the choice field's.
bool colour_box(float width, const std::optional<Rgb>& shown, std::span<const NamedColour> names) {
    const float  h = px(kit::size::field_h);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const bool   pressed = ImGui::InvisibleButton("##box", ImVec2(width, h));
    const ImVec2 to(at.x + width, at.y + h);
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(at, to, tok::bg_field, px(4));
    draw->AddRect(at, to, ImGui::IsItemHovered() || ImGui::IsItemFocused() ? tok::text_faint : tok::border_field, px(4));
    float x = at.x + px(8);
    if (shown) {
        const float side = px(14);
        const ImVec2 swatch(x, at.y + (h - side) * 0.5f);
        draw->AddRectFilled(swatch, ImVec2(x + side, swatch.y + side), screen_colour(*shown), px(3));
        draw->AddRect(swatch, ImVec2(x + side, swatch.y + side), tok::border_field, px(3));
        x += side + px(8);
    }
    draw->AddText(ImVec2(x, at.y + (h - ImGui::GetFontSize()) * 0.5f), shown ? tok::text : tok::text_dim, name_of(shown, names));
    draw->AddText(ImGui::GetFont(), px(12), ImVec2(to.x - px(20), at.y + (h - px(12)) * 0.5f), tok::text_dim, ICON_LC_CHEVRON_DOWN);
    return pressed;
}

}  // namespace

std::span<const NamedColour> object_colours() { return kObjectColours; }
std::span<const NamedColour> light_colours() { return kLightColours; }

FieldState colour_field(const ui::UserLabel& label, const std::optional<Rgb>& shown, std::span<const NamedColour> names, Rgb& now) {
    const float room = ImGui::GetContentRegionAvail().x;
    ImGui::BeginGroup();
    ImGui::PushID(label.imgui());
    const ImGuiID id = ImGui::GetID("colour");
    const float   h = px(kit::size::field_h);
    float         box_w = room;
    if (const std::string_view text = label.shown(); !text.empty()) {
        const float  label_w = std::min(px(102), room * 0.42f);   // the columns of fields.cpp
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const ImVec2 far_corner(at.x + label_w, at.y + h);
        ImGui::PushStyleColor(ImGuiCol_Text, tok::text_2);
        ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), ImVec2(at.x, at.y + (h - ImGui::GetFontSize()) * 0.5f), far_corner, far_corner.x,
                                  far_corner.x, text.data(), text.data() + text.size(), nullptr);
        ImGui::PopStyleColor();
        ImGui::Dummy(ImVec2(label_w, h));
        ImGui::SameLine(0.f, px(8));
        box_w = std::max(room - label_w - px(8), px(24));
    }

    FieldState state = FieldState::Idle;
    const bool picking = g_pick.id == id;
    // Another object took this row's place while the picker was held: the pick was not for it.
    const bool stale = picking && (g_pick.start.has_value() != shown.has_value() || (shown && !same(*shown, *g_pick.start)));
    if (stale) {
        g_pick = {};
        state = FieldState::Cancelled;
    }
    const bool live = picking && !stale;

    if (colour_box(box_w, live ? std::optional<Rgb>(g_pick.value) : shown, names)) ImGui::OpenPopup("pick");
    if (ImGui::BeginPopup("pick")) {
        const float cell = px(52);
        for (std::size_t i = 0; i < names.size(); ++i) {
            if (i % kColumns != 0) ImGui::SameLine(0.f, px(6));
            const Rgb& c = names[i].srgb;
            ImGui::PushID(static_cast<int>(i));
            if (ImGui::ColorButton(names[i].name, ImVec4(c.r, c.g, c.b, 1.f), ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoDragDrop, ImVec2(cell, h))) {
                now = c;
                state = FieldState::Final;
                g_pick = {};
                ImGui::CloseCurrentPopup();
            }
            ImGui::SetItemTooltip("%s", names[i].name);
            ImGui::PopID();
        }
        ImGui::Spacing();
        ImGui::TextUnformatted("Other colour");
        const Rgb              from = live ? g_pick.value : shown.value_or(Rgb{1.f, 1.f, 1.f});
        std::array<float, 3>   rgb{from.r, from.g, from.b};
        constexpr ImGuiColorEditFlags kPicker = ImGuiColorEditFlags_NoAlpha | ImGuiColorEditFlags_NoSidePreview | ImGuiColorEditFlags_DisplayRGB | ImGuiColorEditFlags_DisplayHSV;
        ImGui::SetNextItemWidth(cell * kColumns + px(6) * (kColumns - 1));
        if (ImGui::ColorPicker3("##other", rgb.data(), kPicker) && state == FieldState::Idle) {
            if (!live) g_pick = {id, shown, {}};
            g_pick.value = {rgb[0], rgb[1], rgb[2]};
        }
        ImGui::EndPopup();
    }

    if (g_pick.id == id && state == FieldState::Idle) {
        now = g_pick.value;
        const bool held = ImGui::IsAnyItemActive() || ImGui::IsMouseDown(ImGuiMouseButton_Left);
        if (held && ImGui::IsKeyPressed(ImGuiKey_Escape)) state = FieldState::Cancelled;
        else if (held) state = FieldState::Preview;
        else state = !shown || !same(*shown, now) ? FieldState::Final : FieldState::Cancelled;
        if (state != FieldState::Preview) g_pick = {};
    }
    ImGui::PopID();
    ImGui::EndGroup();
    return state;
}

}  // namespace echo::shell

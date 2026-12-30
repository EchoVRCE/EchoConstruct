#include <lucide_icons.h>
#include "canvas_editor.hpp"
#include "editor_kit.hpp"
#include <ui/inspect_setup.hpp>
#include <ui/screen_edits.hpp>
#include <ui/screen_model.hpp>
#include <echo/assembler/canvas_stage.hpp>
#include <echo/codecs/ui_canvas.hpp>
#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/document-model/ui_canvas_edits.hpp>
#include <echo/persistence/canvas_edits.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <imgui.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <ui/gamemode_screen.hpp>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <span>
#include <string>
#include "../kit_imgui.hpp"

namespace echo::ui::inspect {
using namespace editor_kit;
void screen_script_header(EditContext&);   // screen_ui_editors.cpp
}  // namespace echo::ui::inspect

namespace echo::ui::inspect::canvas {

// A text's size, where it sits in its box, and its font: the same controls on the Inspector card and on the Screens
// page (screens_page.cpp declares it too). Returns the style chosen this frame.
std::optional<screen_edits::TextStyle> text_style_fields(const codecs::CanvasDoc& doc, const codecs::CanvasElement& e, int index);

namespace {

using VK = registry::ValueKind;
using codecs::CanvasDoc;
using codecs::CanvasElement;
using codecs::CanvasField;

struct CachedCanvas {
    u64                      asset{};
    std::optional<CanvasDoc> doc;
    std::string              problem;
};

using CanvasBytesSource = std::function<std::optional<std::vector<u8>>(u64 asset)>;
std::shared_ptr<const CanvasByteStore> g_store;
CanvasBytesSource         g_source;
ScreenModelCache          g_screens{[](u64 id) -> const std::vector<u8>* {
    if (!g_store) return nullptr;
    const auto it = g_store->find(id);
    return it != g_store->end() ? &it->second : nullptr;
}};
std::vector<CachedCanvas> g_cache;

struct PanelState {
    u64    asset = 0;
    int    selected = -1;
    bool   dragging = false;
    ImVec2 drag{};
    int    text_owner = -1;   // element whose text the buffer holds
    std::array<char, 1024> text{};
    std::array<char, 64>   name{};
    std::array<char, 32>   image_filter{};
    std::string            add_problem;
    std::optional<u64>     select_sym;    // an element just added, by symbol: selected once the card shows it
    std::string            move_problem;  // why the last move was refused
    int                    geometry_owner = -1;   // element whose position and size the fields below hold
    std::array<f32, 4>     geometry{};            // x, y, width, height in canvas pixels
};
PanelState g_panel;

const CachedCanvas& stock_canvas(u64 asset) {
    for (const CachedCanvas& c : g_cache) {
        if (c.asset == asset) return c;
    }
    CachedCanvas c{asset, std::nullopt, {}};
    std::optional<std::vector<u8>> bytes = g_source ? g_source(asset) : std::nullopt;
    if (!bytes) {
        c.problem = "The screen file was not found in your game install, so it cannot be shown or edited.";
    } else if (Result<CanvasDoc> doc = codecs::decode_canvas(*bytes); doc.ok()) {
        c.doc = std::move(doc.value());
        c.doc->asset = asset;
    } else {
        c.problem = "This screen could not be read: " + doc.diagnostics().front().message;
    }
    g_cache.push_back(std::move(c));
    return g_cache.back();
}

u64 canvas_asset(const EditContext& ctx) {
    const model::FieldValue* v = ctx.value("uiasset");
    if (!v) return 0;
    if (const u64* raw = std::get_if<u64>(&v->v)) return *raw;
    if (const Symbol64* sym = std::get_if<Symbol64>(&v->v)) return static_cast<u64>(*sym);
    return 0;
}

const CanvasField* field_of(const CanvasElement& e, std::string_view path) {
    for (const CanvasField& f : e.fields) {
        if (f.path == path) return &f;
    }
    return nullptr;
}

std::string_view text_at(const CanvasDoc& doc, const CanvasField& f) {
    const char* at = reinterpret_cast<const char*>(doc.bytes.data() + f.offset);
    return {at, strnlen(at, f.width)};
}

std::optional<std::array<f32, 4>> lanes_at(const CanvasDoc& doc, const CanvasElement& e, std::string_view path) {
    const CanvasField* f = field_of(e, path);
    if (!f || f->width != 16) return std::nullopt;
    return model::canvas_f32x4({doc.bytes.data() + f->offset, 16});
}

const model::CanvasFieldEdit* added_record(const model::Document&, u64 asset, const CanvasElement&);

std::string_view kind_name(u32 kind_code) {
    switch (static_cast<codecs::UiPrimType>(kind_code)) {
        case codecs::UiPrimType::Text: return "Text";
        case codecs::UiPrimType::Group: return "Panel";
        case codecs::UiPrimType::Sprite: return "Image";
        case codecs::UiPrimType::ChildCanvas: return "Sub-canvas";
    }
    return "Other";
}

// Formatted on the stack: the element list draws one per row every frame. with_id appends "##<name>" for the row's id.
struct ElementLabel {
    char        text[192];
    const char* c_str() const { return text; }
};

ElementLabel element_label(const CanvasDoc& doc, const CanvasElement& e, bool added, bool with_id) {
    ElementLabel out;
    std::size_t  used = 0;
    const auto   append = [&](const char* format, auto... args) {
        const int n = std::snprintf(out.text + used, sizeof out.text - used, format, args...);
        if (n > 0) used = std::min(used + static_cast<std::size_t>(n), sizeof out.text - 1);
    };
    const std::string_view kind = kind_name(e.kind_code);
    append("%.*s%s", static_cast<int>(kind.size()), kind.data(), added ? " (added)" : "");
    if (const CanvasField* text = field_of(e, "text")) {
        const std::string_view shown = text_at(doc, *text);
        if (shown.empty()) append("  (empty)");
        else append("  \"%.*s%s", static_cast<int>(std::min<std::size_t>(shown.size(), 32)), shown.data(), shown.size() > 32 ? "...\"" : "\"");
    }
    if (with_id) append("##%.*s", static_cast<int>(e.name.size()), e.name.data());
    return out;
}

// Through the actor's own copy of the canvas (copy-on-write), so other objects showing it keep their screen.
bool submit_edit(EditContext& ctx, const CanvasElement& e, std::string_view path, std::vector<u8> value, const std::string& label) {
    std::vector<persist::CanvasValue> values;
    values.push_back({e.name_sym, std::string(path), std::move(value)});
    Result<persist::AuthoredCommand> cmd = persist::author_actor_canvas_edits(ctx.document(), ctx.actor().id, std::move(values), label);
    return cmd.ok() && ctx.submit(std::move(cmd.value()), label).ok();
}

std::string reason_of(std::span<const Diagnostic> diagnostics) {
    return diagnostics.empty() ? std::string("no reason was given") : diagnostics.front().message;
}

// Through the fields the game lays the element out by (screen_edits::layout). A refusal shows under the card.
void move_element(EditContext& ctx, const CanvasDoc& doc, int index, f32 x, f32 y, f32 w, f32 h) {
    const Status moved = screen_edits::layout(ctx.controller(), ctx.actor().id, 0, doc.elements[index].name_sym, {x, y, x + w, y + h});
    g_panel.move_problem = moved.ok() ? std::string() : reason_of(moved.diagnostics());
}

// Through the actor's own copy as well: a copy shared with a duplicate stays as it is for the other object.
void clear_element(EditContext& ctx, const CanvasElement& e, persist::CanvasClear what, const char* label) {
    Result<persist::AuthoredCommand> cmd = persist::author_actor_canvas_clear(ctx.document(), ctx.actor().id, e.name_sym, what, label);
    if (cmd.ok()) ctx.submit(std::move(cmd.value()), label);
}

ImU32 to_imgui(const std::array<f32, 4>& c, f32 alpha_scale = 1.f) {
    return ImGui::ColorConvertFloat4ToU32(ImVec4(c[0], c[1], c[2], std::clamp(c[3] * alpha_scale, 0.f, 1.f)));
}

const model::CanvasFieldEdit* added_record(const model::Document& document, u64 asset, const CanvasElement& e) {
    return model::find_canvas_edit(document, asset, e.name_sym, codecs::kCanvasAddPath);
}

}  // namespace

std::optional<std::pair<u64, u32>> text_donor(u64 source) {
    const std::optional<screen_edits::ButtonDonor> d = screen_edits::find_donor(source, screen_edits::ElementKind::Text);
    return d ? std::optional<std::pair<u64, u32>>(std::pair{d->canvas, d->prim}) : std::nullopt;
}

std::optional<std::vector<u8>> stock_canvas_bytes(u64 canvas) { return screen_edits::stock_canvas_bytes(canvas); }

namespace {

// One undo entry, checked against the canvas exactly as the export will apply it (screen_edits::add).
void add_element(EditContext& ctx, screen_edits::ElementSpec spec, const char* label) {
    g_panel.add_problem.clear();
    if (spec.name.empty()) {
        g_panel.add_problem = "Give the new element a name.";
        return;
    }
    Result<screen_edits::Added> added = screen_edits::add(ctx.controller(), ctx.actor().id, 0, std::span(&spec, 1), label);
    if (!added.ok()) {
        g_panel.add_problem = added.diagnostics().empty() ? std::string("no reason was given") : added.diagnostics().front().message;
        return;
    }
    g_panel.select_sym = added.value().names.front().symbol;
    g_panel.name.fill('\0');
}

std::array<f32, 4> centred(const CanvasDoc& doc, f32 w, f32 h) {
    w = std::min(w, static_cast<f32>(doc.px_w));
    h = std::min(h, static_cast<f32>(doc.px_h));
    const f32 x = std::round((doc.px_w - w) * 0.5f), y = std::round((doc.px_h - h) * 0.5f);
    return {x, y, x + std::round(w), y + std::round(h)};
}

void draw_add_section(EditContext& ctx, const CanvasDoc& doc) {
    kit::SubHeading("Add to this screen");
    if (!doc.framing_proven) {
        ::echo::shell::kit::TextDisabled("This screen's layout is not fully decoded, so nothing can be added to it.");
        return;
    }
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.5f);
    ::echo::shell::kit::InputTextWithHint(::echo::shell::kit::label("Name"), "text_1", g_panel.name.data(), g_panel.name.size());
    if (ImGui::IsItemHovered()) ::echo::shell::kit::SetTooltip("Scripts find a screen element by this name (Set UI Text and similar nodes).");
    using screen_edits::ElementKind;
    const auto name_or = [&](std::string_view word) {
        return g_panel.name[0] != '\0' ? std::string(g_panel.name.data()) : screen_edits::free_name(doc, word);
    };
    if (kit::Button("Add text")) {
        add_element(ctx, {.kind = ElementKind::Text, .rect = centred(doc, doc.px_w * 0.5f, doc.px_h * 0.15f), .name = name_or("text"),
                          .text = "New text"},
                    "Add screen text");
    }
    if (ImGui::IsItemHovered()) ::echo::shell::kit::SetTooltip("A text line in the screen's own font, copied from a stock text element.");
    ImGui::SameLine();
    if (kit::Button("Add panel")) {
        add_element(ctx, {.kind = ElementKind::Panel, .rect = centred(doc, doc.px_w * 0.4f, doc.px_h * 0.3f), .name = name_or("panel")},
                    "Add screen panel");
    }
    if (ImGui::IsItemHovered()) ::echo::shell::kit::SetTooltip("A solid rectangle, copied from a stock panel. Set its colour and opacity below.");
    ImGui::SameLine();
    if (kit::Button("Add image...")) ImGui::OpenPopup("##canvas_images");
    if (ImGui::IsItemHovered()) ::echo::shell::kit::SetTooltip("An image from the textures the game's own screens use, in your install.");
    if (ImGui::BeginPopup("##canvas_images")) {
        const std::span<const screen_edits::StockImage> images = screen_edits::stock_images();
        ImGui::SetNextItemWidth(260.f);
        ::echo::shell::kit::InputTextWithHint(::echo::shell::kit::label("##image_filter"), "filter by name", g_panel.image_filter.data(), g_panel.image_filter.size());
        if (images.empty()) ::echo::shell::kit::TextDisabled("No stock screen in your install uses an image.");
        if (ImGui::BeginChild("##image_list", ImVec2(360.f, 280.f))) {
            for (const screen_edits::StockImage& image : images) {
                char line[96];
                std::snprintf(line, sizeof line, "%s   %.0f x %.0f px   on %u stock screen element%s",
                              foundation::id_name(image.texture, foundation::IdKind::Texture).c_str(), image.w, image.h, image.uses, image.uses == 1 ? "" : "s");
                if (g_panel.image_filter[0] != '\0' && std::strstr(line, g_panel.image_filter.data()) == nullptr) continue;
                if (::echo::shell::kit::Selectable(::echo::shell::kit::label(line))) {
                    add_element(ctx, {.kind = ElementKind::Image, .rect = centred(doc, std::max(image.w, 8.f), std::max(image.h, 8.f)),
                                      .name = name_or("image"), .texture = image.texture},
                                "Add screen image");
                    ImGui::CloseCurrentPopup();
                }
            }
        }
        ImGui::EndChild();
        ImGui::EndPopup();
    }
    if (!g_panel.add_problem.empty()) bannerf(kit::Tone::Error, "Not added: %s", g_panel.add_problem.c_str());
}

// Whether element `i` is the one being dragged or inside its subtree: the game lays children out from their parent.
bool within_dragged(const CanvasDoc& doc, int i) {
    for (int guard = 0; i >= 0 && guard <= static_cast<int>(doc.elements.size()); ++guard) {
        if (i == g_panel.selected) return true;
        const CanvasField* parent = field_of(doc.elements[i], "parent");
        if (parent == nullptr || parent->width != 4) return false;
        i32 up = -1;
        std::memcpy(&up, doc.bytes.data() + parent->offset, 4);
        i = up < static_cast<i32>(doc.elements.size()) ? up : -1;
    }
    return false;
}

// A flat drawing of the canvas, each element where the game lays it out. Click selects; dragging the selected
// element moves it and its children (one undo entry on release).
void draw_preview(EditContext& ctx, const CanvasDoc& doc, std::span<const std::array<f32, 4>> layout) {
    if (doc.px_w == 0 || doc.px_h == 0) return;
    const f32 width = std::max(ImGui::GetContentRegionAvail().x, 64.f);
    const f32 scale = std::min(width / doc.px_w, 320.f / doc.px_h);
    const ImVec2 size(doc.px_w * scale, doc.px_h * scale);
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##canvas_preview", size);
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(origin, ImVec2(origin.x + size.x, origin.y + size.y), tok::bg_field);
    draw->PushClipRect(origin, ImVec2(origin.x + size.x, origin.y + size.y), true);

    int hit = -1;
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    for (int i = 0; i < static_cast<int>(doc.elements.size()); ++i) {
        const CanvasElement& e = doc.elements[i];
        if (static_cast<std::size_t>(i) >= layout.size()) break;
        std::optional<std::array<f32, 4>> rect = layout[i];
        if (g_panel.dragging && within_dragged(doc, i)) {
            (*rect)[0] += g_panel.drag.x, (*rect)[2] += g_panel.drag.x;
            (*rect)[1] += g_panel.drag.y, (*rect)[3] += g_panel.drag.y;
        }
        const ImVec2 p0(origin.x + (*rect)[0] * scale, origin.y + (*rect)[1] * scale);
        const ImVec2 p1(origin.x + (*rect)[2] * scale, origin.y + (*rect)[3] * scale);
        const std::array<f32, 4> colour = lanes_at(doc, e, "rgba").value_or(std::array<f32, 4>{1.f, 1.f, 1.f, 1.f});
        const auto kind = static_cast<codecs::UiPrimType>(e.kind_code);
        if (kind == codecs::UiPrimType::Sprite) {
            draw->AddRectFilled(p0, p1, to_imgui(colour, 0.6f));
        } else if (kind == codecs::UiPrimType::Text) {
            draw->AddRect(p0, p1, to_imgui(colour, 0.25f));
            if (const CanvasField* text = field_of(e, "text")) {
                const CanvasField* font = field_of(e, "font_size");
                u32 px = 16;
                if (font && font->width == 4) std::memcpy(&px, doc.bytes.data() + font->offset, 4);
                const f32 shown = std::clamp(px * scale, 6.f, 64.f);
                const std::string_view s = text_at(doc, *text);
                ::echo::shell::kit::AddText(draw, nullptr, shown, p0, to_imgui(colour), ::echo::shell::kit::text(s.data(), s.data() + s.size()), p1.x - p0.x);
            }
        } else {
            draw->AddRect(p0, p1, tok::border_strong);
        }
        if (hovered && mouse.x >= p0.x && mouse.x < p1.x && mouse.y >= p0.y && mouse.y < p1.y) hit = i;
    }
    if (g_panel.selected >= 0 && g_panel.selected < static_cast<int>(doc.elements.size())) {
        if (static_cast<std::size_t>(g_panel.selected) < layout.size()) {
            const std::optional<std::array<f32, 4>> rect = layout[g_panel.selected];
            const ImVec2 d = g_panel.dragging ? g_panel.drag : ImVec2(0, 0);
            draw->AddRect(ImVec2(origin.x + ((*rect)[0] + d.x) * scale, origin.y + ((*rect)[1] + d.y) * scale),
                          ImVec2(origin.x + ((*rect)[2] + d.x) * scale, origin.y + ((*rect)[3] + d.y) * scale),
                          tok::accent, 0.f, 0, 2.f);
        }
    }
    draw->PopClipRect();

    if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
        g_panel.selected = hit;
        g_panel.dragging = false;
    }
    const bool can_move = !ctx.locked() && g_panel.selected >= 0 && static_cast<std::size_t>(g_panel.selected) < layout.size();
    if (can_move && ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
        const ImVec2 delta = ImGui::GetMouseDragDelta(ImGuiMouseButton_Left);
        g_panel.drag = ImVec2(std::round(delta.x / scale), std::round(delta.y / scale));
        g_panel.dragging = true;
    }
    if (g_panel.dragging && ImGui::IsItemDeactivated()) {
        const std::array<f32, 4>& rect = layout[g_panel.selected];
        if (g_panel.drag.x != 0.f || g_panel.drag.y != 0.f) {
            move_element(ctx, doc, g_panel.selected, rect[0] + g_panel.drag.x, rect[1] + g_panel.drag.y, rect[2] - rect[0], rect[3] - rect[1]);
        }
        g_panel.dragging = false;
        g_panel.drag = ImVec2(0, 0);
    }
    if (hovered && hit >= 0 && !g_panel.dragging) ::echo::shell::kit::SetTooltip(::echo::shell::kit::format("%s", element_label(doc, doc.elements[hit], false, false).c_str()));
}

void draw_element_fields(EditContext& ctx, const CanvasDoc& doc, std::span<const std::array<f32, 4>> layout, u64 asset, int index) {
    const CanvasElement& e = doc.elements[index];
    const std::string_view kind = kind_name(e.kind_code);
    char                   heading[48];
    std::snprintf(heading, sizeof heading, "%.*s", static_cast<int>(kind.size()), kind.data());
    kit::SubHeading(ui::shown_text(heading));
    if (const CanvasField* text = field_of(e, "text")) {
        const u32 capacity = text->width - 1;
        if (g_panel.text_owner != g_panel.selected || !ImGui::IsAnyItemActive()) {
            const std::string_view current = text_at(doc, *text);
            std::snprintf(g_panel.text.data(), g_panel.text.size(), "%.*s", static_cast<int>(current.size()), current.data());
            g_panel.text_owner = g_panel.selected;
        }
        const std::size_t limit = std::min<std::size_t>(capacity + 1, g_panel.text.size());
        ::echo::shell::kit::InputText(::echo::shell::kit::label("Text"), g_panel.text.data(), limit);
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            submit_edit(ctx, e, "text", model::canvas_text_bytes(g_panel.text.data()), "Edit screen text");
        }
        if (ImGui::IsItemHovered()) {
            ::echo::shell::kit::SetTooltip(::echo::shell::kit::format("Up to %u characters, the room the game keeps for this text.", capacity));
        }
    }
    if (const std::optional<screen_edits::TextStyle> chosen = text_style_fields(doc, e, index)) {
        for (persist::CanvasValue& value : screen_edits::text_style_values(doc, e, *chosen)) {
            submit_edit(ctx, e, value.path, std::move(value.value), "Edit screen text style");
        }
    }
    if (std::optional<std::array<f32, 4>> rgba = lanes_at(doc, e, "rgba")) {
        static constexpr FieldSpec kColour{.field = "rgba", .label = "Colour", .tooltip = "Tint of this element.",
                                           .widget = Widget::ColourRgb, .colour_space = ColourSpace::Srgb};
        model::FieldValue rgb{VK::Vec3, Vec3{(*rgba)[0], (*rgba)[1], (*rgba)[2]}};
        if (ctx.value_widget(kColour, rgb)) {
            const Vec3& c = std::get<Vec3>(rgb.v);
            const std::array<f32, 4> next{c.x, c.y, c.z, (*rgba)[3]};
            submit_edit(ctx, e, "rgba", model::canvas_f32_bytes(next), "Edit screen colour");
        }
        const screen_edits::FloatField& opacity = screen_edits::float_fields().front();
        const FieldSpec kOpacity{.field = "rgba.a", .label = opacity.label.data(), .tooltip = opacity.tooltip.data(),
                                 .widget = Widget::Slider, .min = opacity.min, .max = opacity.max};
        model::FieldValue alpha{VK::F32, (*rgba)[3]};
        if (ctx.value_widget(kOpacity, alpha)) {
            const std::array<f32, 4> next{(*rgba)[0], (*rgba)[1], (*rgba)[2], std::get<f32>(alpha.v)};
            submit_edit(ctx, e, "rgba", model::canvas_f32_bytes(next), "Edit screen opacity");
        }
    }
    if (static_cast<std::size_t>(index) < layout.size()) {
        // Held across frames while a field is being dragged or typed, so the edit accumulates until release.
        std::array<f32, 4>& g = g_panel.geometry;
        if (g_panel.geometry_owner != index) g_panel.move_problem.clear();
        if (g_panel.geometry_owner != index || !ImGui::IsAnyItemActive()) {
            const std::array<f32, 4>& r = layout[index];
            g = {r[0], r[1], r[2] - r[0], r[3] - r[1]};
            g_panel.geometry_owner = index;
        }
        ::echo::shell::kit::DragFloat2(::echo::shell::kit::label("Position (px)"), &g[0], 1.f, 0.f, 0.f, "%.0f");
        const bool moved = ImGui::IsItemDeactivatedAfterEdit();
        ::echo::shell::kit::DragFloat2(::echo::shell::kit::label("Size (px)"), &g[2], 1.f, 1.f, 16384.f, "%.0f");
        const bool resized = ImGui::IsItemDeactivatedAfterEdit();
        if (moved || resized) move_element(ctx, doc, index, g[0], g[1], std::max(g[2], 1.f), std::max(g[3], 1.f));
        ::echo::shell::kit::TextDisabled("Or drag the element in the preview above. Its child elements move with it, as in game.");
        if (!g_panel.move_problem.empty()) bannerf(kit::Tone::Warn, "Not moved: %s", g_panel.move_problem.c_str());
    }
    const std::span<const model::CanvasFieldEdit> edits = model::canvas_edits_of(ctx.document(), asset);
    const bool added = added_record(ctx.document(), asset, e) != nullptr;
    if (std::any_of(edits.begin(), edits.end(), [&](const model::CanvasFieldEdit& edit) {
            return edit.element == e.name_sym && edit.path != codecs::kCanvasAddPath;
        })) {
        if (kit::Button(ui::shown_text(added ? "Reset" : "Back to the game's own"))) clear_element(ctx, e, persist::CanvasClear::Fields, "Reset screen element");
        if (ImGui::IsItemHovered()) ::echo::shell::kit::SetTooltip("Only this object's screen changes; copies of it keep theirs.");
        ImGui::SameLine();
    }
    if (added) {
        if (kit::Button("Remove element", kit::Kind::Danger)) {
            clear_element(ctx, e, persist::CanvasClear::Element, "Remove screen element");
            g_panel.selected = -1;
        }
        ImGui::SameLine();
    }
    ::echo::shell::kit::TextDisabled("Undo also works.");
}

void draw_canvas(EditContext& ctx) {
    const u64 asset = canvas_asset(ctx);
    if (asset == 0) {
        ::echo::shell::kit::TextDisabled("No screen is set on this component.");
        return;
    }
    if (asset != g_panel.asset) {
        const std::optional<u64> select = g_panel.select_sym;
        g_panel = PanelState{.asset = asset};
        g_panel.select_sym = select;
    }
    const u64 source = model::canvas_source(ctx.document(), asset);
    const CachedCanvas& stock = stock_canvas(source);
    if (!stock.doc) {
        ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("%s", stock.problem.c_str()));
        return;
    }
    const std::shared_ptr<const ScreenView> view = g_screens.view(ctx.document(), asset);
    if (!view->edits_fit) {
        bannerf(kit::Tone::Warn, "This screen's edits no longer fit it, so it shows as stock: %s",
                           view->problems.front().message.c_str());
    }
    const CanvasDoc& doc = view->doc;
    if (g_panel.select_sym) {
        for (int i = 0; i < static_cast<int>(doc.elements.size()); ++i) {
            if (doc.elements[i].name_sym == *g_panel.select_sym) g_panel.selected = i;
        }
        g_panel.select_sym.reset();
    }

    ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("%u x %u px, %zu elements, %zu buttons. Edit it at full size, drawn as the game draws it: Edit on the Screen page, below.",
                       doc.px_w, doc.px_h, doc.elements.size(), view->buttons.size()));
    if (!kit::BeginCard("canvas.quick_edit", "Quick edit here")) {
        kit::EndCard();
        return;
    }
    const std::span<const std::array<f32, 4>> layout = view->rects_px;
    if (layout.empty() && !view->problems.empty()) {
        bannerf(kit::Tone::Warn, "This screen's layout could not be read, so it cannot be previewed or moved: %s",
                           reason_of(view->problems).c_str());
    }
    if (ctx.locked()) ::echo::shell::kit::BeginDisabled(true, "why.object.locked");
    draw_preview(ctx, doc, layout);
    ::echo::shell::kit::TextDisabled(::echo::shell::kit::format("%u x %u px, %zu elements. Click an element to select it.", doc.px_w, doc.px_h, doc.elements.size()));
    ::echo::shell::kit::TextDisabled("Preview values: text is the screen's placeholder. In a match the game shows live scores, names and timers.");

    if (::echo::shell::kit::BeginListBox(::echo::shell::kit::label("##canvas_elements"), ImVec2(-1.f, 7.5f * ImGui::GetTextLineHeightWithSpacing()))) {
        if (doc.elements.empty()) kit::EmptyState(ICON_LC_LIST, "No elements", "This screen holds no text or images.");
        for (int i = 0; i < static_cast<int>(doc.elements.size()); ++i) {
            const bool added = added_record(ctx.document(), asset, doc.elements[i]) != nullptr;
            if (::echo::shell::kit::Selectable(::echo::shell::kit::label(element_label(doc, doc.elements[i], added, true).c_str()), g_panel.selected == i)) g_panel.selected = i;
        }
        ImGui::EndListBox();
    }
    if (g_panel.selected >= 0 && g_panel.selected < static_cast<int>(doc.elements.size())) {
        draw_element_fields(ctx, doc, layout, asset, g_panel.selected);
    }
    draw_add_section(ctx, doc);
    if (ctx.locked()) ::echo::shell::kit::EndDisabled();
    kit::EndCard();
}

const ComponentEditor kCanvasEditor{
    .type_name = "CCanvasUICR",
    .title = "Screen",
    .draw = &draw_canvas,
    .header = &screen_script_header,
};
const ComponentEditorRegistration kRegistration{kCanvasEditor};

}  // namespace

std::optional<screen_edits::TextStyle> text_style_fields(const codecs::CanvasDoc& doc, const codecs::CanvasElement& e, int index) {
    namespace se = screen_edits;
    const std::optional<se::TextStyle> now = se::text_style(doc, e);
    if (!now) return std::nullopt;
    // The size is held per surface while it is dragged, so the canvas is written once, on release.
    struct Held {
        int index{-1};
        int size{};
    };
    static std::map<ImGuiID, Held> held_by_surface;
    Held& held = held_by_surface[ImGui::GetID("##text_style")];
    if (held.index != index || !ImGui::IsAnyItemActive()) held = {index, static_cast<int>(now->size)};
    std::optional<se::TextStyle> chosen;
    ::echo::shell::kit::DragInt(::echo::shell::kit::label("Text size (px)"), &held.size, 1.f, static_cast<int>(se::kTextSizeMin), static_cast<int>(se::kTextSizeMax), "%d", ImGuiSliderFlags_AlwaysClamp);
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        chosen = *now;
        chosen->size = static_cast<u32>(held.size);
    }
    const auto place = [&](f32 se::TextStyle::* lane, f32 value) {
        chosen = *now;
        (*chosen).*lane = value;
    };
    if (kit::BeginSegmented("##text_across")) {
        if (kit::SegmentButton("Left", now->align_x == 0.f)) place(&se::TextStyle::align_x, 0.f);
        if (kit::SegmentButton("Centre", now->align_x == 0.5f)) place(&se::TextStyle::align_x, 0.5f);
        if (kit::SegmentButton("Right", now->align_x == 1.f)) place(&se::TextStyle::align_x, 1.f);
        kit::EndSegmented();
    }
    ImGui::SameLine();
    if (kit::BeginSegmented("##text_updown")) {
        if (kit::SegmentButton("Top", now->align_y == 0.f)) place(&se::TextStyle::align_y, 0.f);
        if (kit::SegmentButton("Middle", now->align_y == 0.5f)) place(&se::TextStyle::align_y, 0.5f);
        if (kit::SegmentButton("Bottom", now->align_y == 1.f)) place(&se::TextStyle::align_y, 1.f);
        kit::EndSegmented();
    }
    if (const std::span<const se::StockFont> fonts = se::stock_fonts(); fonts.size() > 1) {
        if (::echo::shell::kit::BeginCombo(::echo::shell::kit::label("Font"), ::echo::shell::kit::opt_text(se::font_label(now->font).c_str()))) {
            for (const se::StockFont& f : fonts) {
                char line[64];
                std::snprintf(line, sizeof line, "%s   on %u of the game's texts", se::font_label(f.font).c_str(), f.uses);
                if (!::echo::shell::kit::Selectable(::echo::shell::kit::label(line), f.font == now->font)) continue;
                chosen = *now;
                chosen->font = f.font;
            }
            ImGui::EndCombo();
        }
    }
    ::echo::shell::kit::TextDisabled(::echo::shell::kit::format(now->wraps ? "The game breaks this text into lines at its box's width. More lines than fit run past the box."
                                   : "The game does not cut a text to its box: a text wider than its box runs past its edges, as drawn here."));
    return chosen;
}

std::shared_ptr<const ScreenView> screen_view(const model::Document& doc, u64 shown) { return g_screens.view(doc, shown); }

void set_canvas_store(std::shared_ptr<const CanvasByteStore> store) {
    g_store = std::move(store);
    gamemode::set_screen_view_source([](const model::Document& doc, u64 shown) { return g_screens.view(doc, shown); });
    g_source = [](u64 id) -> std::optional<std::vector<u8>> {
        if (!g_store) return std::nullopt;
        const auto it = g_store->find(id);
        return it != g_store->end() ? std::optional<std::vector<u8>>(it->second) : std::nullopt;
    };
    std::vector<u64> catalog;
    if (g_store)
        for (const auto& entry : *g_store) catalog.push_back(entry.first);
    screen_edits::set_canvas_source(g_source, std::move(catalog));
    g_screens.clear();
    g_cache.clear();
}

std::shared_ptr<const CanvasByteStore> stock_canvas_store(const std::filesystem::path& corpus) {
    static std::filesystem::path                  store_root;
    static std::shared_ptr<const CanvasByteStore> store;
    if (store && store_root == corpus) return store;
    auto bytes = std::make_shared<CanvasByteStore>();
    for (const auto& [id, file] : echo::canvas_files(corpus)) {
        std::ifstream in(file, std::ios::binary);
        if (in) bytes->emplace(id, std::vector<u8>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()));
    }
    store = std::move(bytes);
    store_root = corpus;
    return store;
}

}  // namespace echo::ui::inspect::canvas

// "Layers" in the Materials window: a material's layers, its pictures and the picked layer's settings. It draws the state
// of material_editor.cpp; the edits themselves are material_editor_view.cpp's.
#include <ui/shell_layout.hpp>
#include <ui/ux6_parts.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <imgui.h>

#include <lucide_icons.h>

#include <ui/material_api.hpp>

#include "colour_field.hpp"
#include "material_editor.hpp"
#include "material_editor_view.hpp"
#include "material_surface.hpp"
#include "panels.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

using importers::RecipeLayer;
using importers::RecipeSource;
using importers::SourceKind;
using LayerKind = ui::LayerSourceKind;

constexpr const char* kSave = "paint.save";
constexpr std::size_t kNone = static_cast<std::size_t>(-1);

const std::array<ui::UserText, 8> kBlends{"Normal", "Multiply", "Screen", "Overlay", "Add", "Subtract", "Darken", "Lighten"};
const std::array<ui::UserText, 4> kChannels{"Red", "Green", "Blue", "See-through"};
constexpr std::array<const char*, ui::kMapTargets> kTargets{"Colour", "Glow", "Metal", "Roughness", "See-through"};

struct PaintPage {
    ResourceId  material{};
    std::size_t control{ui::kNoSocket};   // the picture the layers were read from; kNoSocket is the whole material
    std::size_t layer{kNone};             // the picked one, an index into the stack
    bool        no_renderer{};
};
PaintPage g;

MaterialEditorUi& state() { return material_editor_state(); }
bool on_picture() { return state().paint.control != ui::kNoSocket; }
bool has_graph() { return state().model.graph.has_value() && state().model.material == state().shown; }

std::size_t layer_count() { return on_picture() ? state().paint.edit.recipe.layers.size() : state().layers.stack.size(); }
bool        layer_picked() { return has_graph() && g.layer < layer_count(); }

std::string error_text(std::span<const Diagnostic> why) { return why.empty() ? std::string("That didn't work.") : why.front().message; }

// After the stack was changed in place. Preview and Cancelled only show it; Final is one undo step.
void layers_changed(Shell& s, FieldState how) {
    if (how == FieldState::Idle) return;
    MaterialEditorUi& ui = state();
    if (!on_picture()) {
        if (how == FieldState::Final) apply_material_layers(s.controller, ui);
        else preview_material_layers(s.controller, ui);
    } else if (RecipeSink* sink = recipe_sink(s)) {
        if (how == FieldState::Final) sink->commit(s.controller, ui.paint.edit);
        else sink->preview(s.controller, ui.paint.edit);
    }
}

template <class Edit>
void edit_layers(Shell& s, Edit edit) {
    if (on_picture()) edit(state().paint.edit.recipe.layers);
    else edit(state().layers.stack);
    layers_changed(s, FieldState::Final);
}

// ---- Fields that write a layer's own value. While one is dragged it shows the layer live, but the field must keep
// getting the value from before the drag.

struct Held {
    ImGuiID id{};
    int     frame{};
    f32     number{};
    Rgb     colour{};
};
Held g_held;

template <class T>
T held_or(ImGuiID id, T Held::*before, const T& now) {
    if (g_held.id != id || g_held.frame < ImGui::GetFrameCount() - 1) return now;
    g_held.frame = ImGui::GetFrameCount();
    return g_held.*before;
}

template <class T>
void take_field(ImGuiID id, FieldState how, T Held::*before, const T& start, const T& next, T& value) {
    if (how == FieldState::Idle) return;
    value = how == FieldState::Cancelled ? start : next;
    if (how == FieldState::Preview) {
        g_held.id = id;
        g_held.frame = ImGui::GetFrameCount();
        g_held.*before = start;
    } else {
        g_held.id = 0;
    }
}

// `per_one`: how many of the field's units one unit of `value` is; 100 for a percentage.
FieldState number(const ui::UserLabel& label, f32& value, const NumberSpec& spec, double per_one = 1, bool slider = true) {
    const ImGuiID id = ImGui::GetID(label.imgui());
    const f32     start = held_or(id, &Held::number, value);
    const double  shown = static_cast<double>(start) * per_one;
    NumberEdit    edit;
    if (slider) slider_field(label, shown, spec, edit);
    else number_field(label, shown, spec, edit);
    const FieldState how = field_state();
    take_field(id, how, &Held::number, start, how == FieldState::Idle ? start : static_cast<f32>(edit.on(shown) / per_one), value);
    return how;
}

FieldState percent(const ui::UserLabel& label, f32& value, double least = 0) { return number(label, value, {.min = least, .max = 100, .unit = "%", .decimals = 0}, 100); }

FieldState whole_number(const ui::UserLabel& label, u32& value, double min, double max) {
    NumberEdit edit;
    if (!number_field(label, static_cast<double>(value), {.min = min, .max = max, .decimals = 0}, edit)) return FieldState::Idle;
    value = static_cast<u32>(std::llround(edit.on(value)));
    return FieldState::Final;
}

template <std::size_t N>
FieldState colour(const ui::UserLabel& label, std::array<f32, N>& value) {
    const ImGuiID    id = ImGui::GetID(label.imgui());
    Rgb              now{value[0], value[1], value[2]};
    const Rgb        start = held_or(id, &Held::colour, now);
    Rgb              picked = start;
    const FieldState how = colour_field(label, start, object_colours(), picked);
    take_field(id, how, &Held::colour, start, picked, now);
    if (how != FieldState::Idle) value[0] = now.r, value[1] = now.g, value[2] = now.b;
    return how;
}

FieldState on_off(const ui::UserLabel& label, bool& value) {
    bool now = false;
    if (!switch_field(label, value, now)) return FieldState::Idle;
    value = now;
    return FieldState::Final;
}

template <class E>
FieldState choice(const ui::UserLabel& label, std::span<const ui::UserText> names, E& value) {
    int now = 0;
    if (!choice_field(label, names, static_cast<int>(value), now)) return FieldState::Idle;
    value = static_cast<E>(now);
    return FieldState::Final;
}

// ---- The left column: what is painted, and the layers from the top down

void pick_stack(Shell& s, std::size_t control) {
    MaterialEditorUi& ui = state();
    if (control == ui::kNoSocket) ui.paint = PaintUi{};
    else material_editor_open_paint(s.controller, ui, control);
}

// Follows the material and the picture: a new stack starts with its top layer picked.
void follow_stack() {
    const PaintUi& paint = state().paint;
    const bool     same = g.material == state().shown && g.control == paint.control;
    g.material = state().shown;
    g.control = paint.control;
    const std::size_t count = layer_count();
    if (!same || g.layer >= count) g.layer = count == 0 ? kNone : count - 1;
}

const char* icon_of(LayerKind kind) {
    switch (kind) {
        case LayerKind::Colour: return ICON_LC_SQUARE;
        case LayerKind::Texture:
        case LayerKind::TextureChannel: return ICON_LC_IMAGE;
        case LayerKind::Noise: return ICON_LC_CLOUD;
        case LayerKind::EdgeWear: return ICON_LC_BRUSH;
        case LayerKind::Gradient: return ICON_LC_BLEND;
    }
    return ICON_LC_LAYERS;
}

const char* icon_of(SourceKind kind) {
    switch (kind) {
        case SourceKind::Image:
        case SourceKind::StockMap: return ICON_LC_IMAGE;
        case SourceKind::Solid: return ICON_LC_SQUARE;
        case SourceKind::LinearGradient:
        case SourceKind::RadialGradient: return ICON_LC_BLEND;
        case SourceKind::Noise: return ICON_LC_CLOUD;
        case SourceKind::Checker: return ICON_LC_GRID_2X2;
    }
    return ICON_LC_LAYERS;
}

void layer_row(std::size_t i, const char* icon, const std::string& name) {
    const std::string label = std::string(icon) + "  " + (name.empty() ? std::string("Layer") : name) + "###row";
    if (kit::Selectable(kit::label(label.c_str()), g.layer == i)) g.layer = i;
}

void draw_layers(Shell& s) {
    if (layer_count() == 0) kit::TextWrapped("No layers yet. Press Add layer to start.");
    if (!on_picture()) {
        const std::vector<ui::PaintLayer>& stack = state().layers.stack;
        for (std::size_t i = stack.size(); i-- > 0;) {
            ImGui::PushID(static_cast<int>(i));
            layer_row(i, icon_of(stack[i].src.kind), stack[i].name);
            ImGui::PopID();
        }
        return;
    }
    std::vector<RecipeLayer>& stack = state().paint.edit.recipe.layers;
    for (std::size_t i = stack.size(); i-- > 0;) {
        ImGui::PushID(static_cast<int>(i));
        if (kit::IconButton("Show or hide", stack[i].visible ? ICON_LC_EYE : ICON_LC_EYE_OFF)) {
            stack[i].visible = !stack[i].visible;
            layers_changed(s, FieldState::Final);
        }
        ImGui::SameLine();
        layer_row(i, icon_of(stack[i].colour.kind), stack[i].name);
        ImGui::PopID();
    }
}

void draw_stack(Shell& s) {
    MaterialEditorUi&         ui = state();
    std::vector<ui::UserText> names{"Whole material"};
    std::vector<std::size_t>  controls{ui::kNoSocket};
    std::vector<std::size_t>  unusable;
    for (std::size_t i = 0; i < ui.model.schema.controls.size(); ++i) {
        const ui::Control& control = ui.model.schema.controls[i];
        if (control.kind != ui::ControlKind::Map) continue;
        if (!control.enabled) {
            unusable.push_back(i);
            continue;
        }
        controls.push_back(i);
        names.push_back(ui::shown_text(control.label.c_str()));
    }
    const auto at = std::ranges::find(controls, ui.paint.control);
    int        now = 0;
    if (choice_field(kit::label("Paint on"), names, at == controls.end() ? std::nullopt : std::optional(static_cast<int>(at - controls.begin())), now)) {
        pick_stack(s, controls[static_cast<std::size_t>(now)]);
    }
    follow_stack();
    if (on_picture() && !ui.paint.format) {
        kit::TextWrapped(kit::format("%s", ui.paint.why.c_str()));
    } else if (!on_picture() && std::ranges::find(ui.layers.has_target, true) == ui.layers.has_target.end()) {
        kit::TextWrapped("This material has no picture that layers could be painted on.");
    } else {
        draw_layers(s);
    }
    if (unusable.empty()) return;
    ImGui::Spacing();
    const std::string title = "Can't be painted (" + std::to_string(unusable.size()) + ")###unusable";
    if (!kit::TreeNode(kit::label(title.c_str()))) return;
    for (const std::size_t i : unusable) {
        const ui::Control& control = ui.model.schema.controls[i];
        kit::TextDisabled(kit::format("%s", control.label.c_str()));
        if (!control.why.empty() && ImGui::IsItemHovered()) kit::SetTooltip(kit::format("%s", control.why.c_str()));
    }
    ImGui::TreePop();
}

// ---- How the material looks, and what is going on

void draw_state(Shell& s) {
    const MaterialEditorUi& ui = state();
    if (ui.library.import) kit::TextDisabled("Opening the material...");
    if (on_picture()) {
        if (const RecipeSink* sink = recipe_sink(s)) {
            switch (sink->slot_state(ui.paint.edit.ref, ui.paint.edit.input)) {
                case ui::RecipeCommitQueue::Slot::Previewing: kit::TextDisabled("Showing the change in the map..."); break;
                case ui::RecipeCommitQueue::Slot::Committing: kit::TextDisabled("Making the full-size picture..."); break;
                case ui::RecipeCommitQueue::Slot::Failed: kit::TextColored(to_vec4(tok::warn), kit::format("%s", sink->last_error().c_str())); break;
                case ui::RecipeCommitQueue::Slot::Idle: break;
            }
        }
    } else if (ui.layers.baker != nullptr) {
        if (ui.layers.baker->busy()) kit::TextDisabled("Painting the layers into the material...");
        else if (!ui.layers.baker->last_error().empty()) kit::TextColored(to_vec4(tok::warn), kit::format("%s", ui.layers.baker->last_error().c_str()));
    }
    if (!ui.refusal.empty()) kit::TextColored(to_vec4(tok::warn), kit::format("%s", ui.refusal.c_str()));
    if (!ui.notice.empty()) kit::TextDisabled(kit::format("%s", ui.notice.c_str()));
}

void draw_pictures(Shell& s) {
    MaterialEditorUi& ui = state();
    draw_surface_pictures(s, 0, ui.model.graph->summary);
    ImGui::Spacing();
    if (!on_picture()) draw_layer_thumbs(ui);
    draw_material_quest_badge(ui);
    draw_state(s);
}

// ---- The picked layer, where it shows, the picture and tiling

void keep(FieldState& all, FieldState one) {
    if (one != FieldState::Idle) all = one;
}

FieldState source_fields(RecipeSource& src) {
    FieldState how = FieldState::Idle;
    switch (src.kind) {
        case SourceKind::Solid: keep(how, colour(kit::label("Colour"), src.a)); break;
        case SourceKind::LinearGradient:
        case SourceKind::RadialGradient:
            keep(how, colour(kit::label("From"), src.a));
            keep(how, colour(kit::label("To"), src.b));
            if (src.kind == SourceKind::LinearGradient) keep(how, number(kit::label("Angle"), src.angle_deg, {.min = 0, .max = 360, .unit = "\u00b0", .decimals = 0}));
            break;
        case SourceKind::Noise:
            keep(how, colour(kit::label("Dark"), src.b));
            keep(how, colour(kit::label("Light"), src.a));
            keep(how, number(kit::label("Spots across"), src.scale, {.min = 0.5, .max = 64, .decimals = 1}));
            keep(how, percent(kit::label("Fine detail"), src.roughness));
            keep(how, whole_number(kit::label("Pattern"), src.seed, 0, 99999));
            break;
        case SourceKind::Checker:
            keep(how, colour(kit::label("First colour"), src.a));
            keep(how, colour(kit::label("Second colour"), src.b));
            keep(how, number(kit::label("Squares across"), src.scale, {.min = 1, .max = 64, .decimals = 0}));
            break;
        case SourceKind::Image:
        case SourceKind::StockMap:
            keep(how, whole_number(kit::label("Repeat across"), src.repeat_u, 1, 16));
            keep(how, whole_number(kit::label("Repeat up"), src.repeat_v, 1, 16));
            break;
    }
    bool tinted = src.tint.has_value();
    if (const FieldState one = on_off(kit::label("Tint it"), tinted); one != FieldState::Idle) {
        src.tint = tinted ? std::optional(std::array<f32, 3>{1.f, 1.f, 1.f}) : std::nullopt;
        how = one;
    }
    if (src.tint) keep(how, colour(kit::label("Tint"), *src.tint));
    if (kit::TreeNode(kit::label("Adjust"))) {
        keep(how, percent(kit::label("Brightness"), src.brightness, -100));
        keep(how, percent(kit::label("Contrast"), src.contrast, -100));
        keep(how, percent(kit::label("Colourfulness"), src.saturation, -100));
        keep(how, number(kit::label("Shift colours"), src.hue_deg, {.min = -180, .max = 180, .unit = "\u00b0", .decimals = 0}));
        keep(how, number(kit::label("Midtones"), src.gamma, {.min = 0.2, .max = 5, .decimals = 2}));
        keep(how, on_off(kit::label("Swap light and dark"), src.invert));
        ImGui::TreePop();
    }
    return how;
}

FieldState picture_choice(u64& texture) {
    const std::vector<LayerMapChoice>& maps = state().layers.maps;
    std::vector<ui::UserText>          names;
    for (const LayerMapChoice& m : maps) names.push_back(ui::shown_text(m.label.c_str()));
    const auto at = std::ranges::find(maps, texture, &LayerMapChoice::texture);
    int        now = 0;
    if (!choice_field(kit::label("Picture"), names, at == maps.end() ? std::nullopt : std::optional(static_cast<int>(at - maps.begin())), now)) return FieldState::Idle;
    texture = maps[static_cast<std::size_t>(now)].texture;
    return FieldState::Final;
}

// Colour and Glow take a colour; the others one amount, kept in all three channels.
FieldState paint_value(const ui::UserLabel& label, bool amount, std::array<f32, 4>& value) {
    if (!amount) return colour(label, value);
    const FieldState how = percent(label, value[0]);
    value[1] = value[2] = value[0];
    return how;
}

FieldState whole_fields(ui::PaintLayer& layer) {
    const PaintLayersUi&      p = state().layers;
    FieldState                how = FieldState::Idle;
    std::vector<ui::UserText> names;
    std::vector<std::size_t>  targets;
    for (std::size_t t = 0; t < ui::kMapTargets; ++t) {
        if (!p.has_target[t]) continue;
        targets.push_back(t);
        names.push_back(ui::shown_text(kTargets[t]));
    }
    const auto at = std::ranges::find(targets, static_cast<std::size_t>(layer.target));
    int        now = 0;
    if (choice_field(kit::label("Changes"), names, at == targets.end() ? std::nullopt : std::optional(static_cast<int>(at - targets.begin())), now)) {
        layer.target = static_cast<ui::MapTarget>(targets[static_cast<std::size_t>(now)]);
        how = FieldState::Final;
    }
    const bool  amount = layer.target != ui::MapTarget::Colour && layer.target != ui::MapTarget::Glow;
    ui::Source& src = layer.src;
    switch (src.kind) {
        case LayerKind::Colour: keep(how, paint_value(kit::label(amount ? "Amount" : "Colour"), amount, src.colour)); break;
        case LayerKind::Texture: keep(how, picture_choice(src.texture)); break;
        case LayerKind::TextureChannel:
            keep(how, picture_choice(src.texture));
            keep(how, choice(kit::label("Channel"), kChannels, src.channel));
            break;
        case LayerKind::Noise:
            keep(how, paint_value(kit::label("From"), amount, src.colour));
            keep(how, paint_value(kit::label("To"), amount, src.colour_b));
            keep(how, number(kit::label("Spots across"), src.scale, {.min = 1, .max = 64, .decimals = 0}));
            keep(how, whole_number(kit::label("Pattern"), src.seed, 0, 99999));
            break;
        case LayerKind::Gradient:
            keep(how, paint_value(kit::label("From"), amount, src.colour));
            keep(how, paint_value(kit::label("To"), amount, src.colour_b));
            keep(how, on_off(kit::label("Round"), src.radial));
            if (!src.radial) keep(how, number(kit::label("Angle"), src.angle_deg, {.min = -180, .max = 180, .unit = "\u00b0", .decimals = 0}));
            break;
        case LayerKind::EdgeWear:
            keep(how, paint_value(kit::label(amount ? "Amount" : "Colour"), amount, src.colour));
            keep(how, percent(kit::label("Wear"), src.amount));
            item_tooltip("paint.wear");
            keep(how, number(kit::label("Break-up"), src.scale, {.min = 1, .max = 64, .decimals = 0}));
            break;
    }
    return how;
}

template <class Layer>
FieldState blend_fields(Layer& layer) {
    FieldState how = FieldState::Idle;
    keep(how, choice(kit::label("Mixes as"), kBlends, layer.blend));
    keep(how, percent(kit::label("Strength"), layer.opacity));
    return how;
}

std::string mask_name(const ui::PaintLayer& layer) {
    if (!layer.mask) return "Everywhere";
    for (const LayerMapChoice& m : state().layers.maps) {
        if (m.resource == layer.mask) return m.label;
    }
    return "A picture";
}

void draw_layer_details(Shell& s) {
    FieldState how = FieldState::Idle;
    if (on_picture()) {
        RecipeLayer& layer = state().paint.edit.recipe.layers[g.layer];
        if (begin_section("paint.layer", "Layer", ui::shown_text(layer.name.c_str()), true)) {
            if (text_field(kit::label("Name"), layer.name)) how = FieldState::Final;
            keep(how, source_fields(layer.colour));
            keep(how, blend_fields(layer));
            end_section();
        }
        if (layer.mask && begin_section("paint.mask", "Mask", nullptr, true)) {
            ImGui::PushID("mask");
            kit::TextWrapped("The layer shows where this is light and hides where it is dark.");
            keep(how, source_fields(*layer.mask));
            ImGui::PopID();
            end_section();
        }
    } else {
        ui::PaintLayer& layer = state().layers.stack[g.layer];
        if (begin_section("paint.layer", "Layer", ui::shown_text(layer.name.c_str()), true)) {
            if (text_field(kit::label("Name"), layer.name)) how = FieldState::Final;
            keep(how, whole_fields(layer));
            keep(how, blend_fields(layer));
            kit::TextDisabled(kit::format("Shows: %s", mask_name(layer).c_str()));
            end_section();
        }
    }
    layers_changed(s, how);
}

void draw_picture_section(Shell& s) {
    importers::TextureRecipe& recipe = state().paint.edit.recipe;
    if (!begin_section("paint.picture", "This picture")) return;
    FieldState                            how = FieldState::Idle;
    constexpr std::array<u32, 6>          kSizes{0, 256, 512, 1024, 2048, 4096};
    static const std::array<ui::UserText, 6> kSizeNames{"Automatic", "256 px", "512 px", "1024 px", "2048 px", "4096 px"};
    const auto                            at = std::ranges::find(kSizes, recipe.width);
    int                                   now = 0;
    if (choice_field(kit::label("Size"), kSizeNames, at == kSizes.end() ? std::nullopt : std::optional(static_cast<int>(at - kSizes.begin())), now)) {
        recipe.width = recipe.height = kSizes[static_cast<std::size_t>(now)];
        how = FieldState::Final;
    }
    item_tooltip("paint.size");
    if (recipe.target == importers::RecipeTarget::Normal) {
        kit::TextWrapped("Layers here are heights: light is raised, dark is sunk.");
        keep(how, number(kit::label("Bump strength"), recipe.height_strength, {.min = 0, .max = 8, .decimals = 2}));
    } else if (recipe.target == importers::RecipeTarget::Surface) {
        kit::TextWrapped("Where no layer paints:");
        keep(how, percent(kit::label("Metal"), recipe.surface.constant[0]));
        keep(how, percent(kit::label("Roughness"), recipe.surface.constant[1]));
        keep(how, percent(kit::label("Takes the tint"), recipe.surface.constant[2]));
        keep(how, percent(kit::label("Matt colour"), recipe.surface.constant[3]));
    }
    layers_changed(s, how);
    end_section();
}

struct TilingEdit {
    FieldState      how{FieldState::Idle};
    ui::UvTransform value;
};

TilingEdit tiling_fields(ui::UvTransform value, bool rotation, bool scroll) {
    TilingEdit       out{.value = value};
    const NumberSpec repeats{.min = ui::kMinTile, .max = ui::kMaxTile, .unit = "x", .decimals = 2};
    const NumberSpec slide{.min = -100, .max = 100, .unit = "%", .decimals = 0};
    keep(out.how, number(kit::label("Repeat across"), out.value.tile_u, repeats, 1, false));
    keep(out.how, number(kit::label("Repeat up"), out.value.tile_v, repeats, 1, false));
    keep(out.how, number(kit::label("Slide across"), out.value.offset_u, slide, 100));
    keep(out.how, number(kit::label("Slide up"), out.value.offset_v, slide, 100));
    if (rotation) keep(out.how, number(kit::label("Turn"), out.value.rotation_deg, {.min = -180, .max = 180, .unit = "\u00b0", .decimals = 0}));
    if (scroll) {
        keep(out.how, number(kit::label("Moves by itself"), out.value.scroll, {.min = -4, .max = 4, .unit = "/s", .decimals = 2}));
        item_tooltip("paint.scroll");
    }
    return out;
}

void draw_tiling(Shell& s) {
    MaterialEditorUi&      ui = state();
    const ui::UvPlan&      plan = ui.model.uv_plan;
    const ui::UvTransform& linked = ui.model.uv.linked;
    const std::string      summary = plan.channel == ui::UvChannel::None ? std::string("Not for this material")
                                                                         : std::string(kit::format("%.3g x %.3g", linked.tile_u, linked.tile_v).c_str());
    if (!begin_section("paint.tiling", "Tiling", ui::shown_text(summary))) return;
    if (plan.channel == ui::UvChannel::None) {
        kit::TextWrapped(kit::format("%s", plan.why.empty() ? "This material's pictures can't be repeated." : plan.why.c_str()));
        return end_section();
    }
    if (plan.channel == ui::UvChannel::Mesh && plan.stock_users > 0) kit::TextWrapped(kit::format("Changes your imported models. %u of the game's own objects stay as they are.", plan.stock_users));
    // An imported model is rewritten once, on release, so until then its field shows the value being dragged.
    if (const TilingEdit edit = tiling_fields(ui.uv_pending ? *ui.uv_pending : linked, plan.rotation, plan.scroll); edit.how != FieldState::Idle) {
        material_editor_drag_tiling(s.controller, ui, edit.value, false);
        if (edit.how != FieldState::Preview) material_editor_drag_tiling(s.controller, ui, {}, true);
    }
    if (!ui.model.uv.groups.empty() && kit::TreeNode(kit::label("Each picture on its own"))) {
        for (std::size_t i = 0; i < ui.model.uv.groups.size(); ++i) {
            const ui::UvGroupValue& group = ui.model.uv.groups[i];
            ImGui::PushID(static_cast<int>(i));
            const std::string title = group.label + (group.overridden ? " (changed)" : "") + "###group";
            if (kit::TreeNode(kit::label(title.c_str()))) {
                if (!group.previewed) kit::TextWrapped("The editor doesn't show this one repeated. The game does.");
                if (const TilingEdit edit = tiling_fields(group.value, false, false); edit.how != FieldState::Idle) set_material_uv_group_value(s.controller, ui, i, edit.value);
                if (group.overridden && kit::Button("Same as the others")) reset_material_uv_group_value(s.controller, ui, i);
                ImGui::TreePop();
            }
            ImGui::PopID();
        }
        ImGui::TreePop();
    }
    end_section();
}

void draw_layer_fields(Shell& s) {
    if (on_picture() && !state().paint.format) kit::TextWrapped("This picture can't be painted.");
    else if (layer_picked()) draw_layer_details(s);
    else kit::TextWrapped("Add a layer, or pick one in the list, to change it here.");
    if (on_picture() && state().paint.format) draw_picture_section(s);
    draw_tiling(s);
}

// ---- The bar

const char* blocked(const Shell&) {
    if (!has_graph()) return "This material can't be painted.";
    if (!on_picture()) return std::ranges::find(state().layers.has_target, true) == state().layers.has_target.end() ? "This material has no picture that layers could be painted on." : nullptr;
    if (!state().paint.format) return "This picture can't be painted.";
    return g.no_renderer ? "One picture can be painted only while the 3D view is running." : nullptr;
}

const char* needs_layer(const Shell& s) {
    if (const char* why = blocked(s)) return why;
    return layer_picked() ? nullptr : "Pick a layer first.";
}

const char* needs_room(const Shell& s) {
    if (const char* why = blocked(s)) return why;
    return layer_count() >= (on_picture() ? std::size_t{importers::kRecipeMaxLayers} : ui::kMaxPaintLayers) ? "There are 16 layers already. That's the most a material can have." : nullptr;
}

const char* duplicate_blocked(const Shell& s) {
    const char* why = needs_layer(s);
    return why != nullptr ? why : needs_room(s);
}

const char* source_name(SourceKind kind) {
    switch (kind) {
        case SourceKind::Image: return "Picture";
        case SourceKind::Solid: return "Colour";
        case SourceKind::LinearGradient: return "Gradient";
        case SourceKind::RadialGradient: return "Round gradient";
        case SourceKind::Noise: return "Noise";
        case SourceKind::Checker: return "Checker";
        case SourceKind::StockMap: return "The picture as it was";
    }
    return "Layer";
}

template <LayerKind kKind>
void add_whole_layer(Shell& s) {
    MaterialEditorUi& ui = state();
    g.layer = ui.layers.stack.size();
    ui.layers.stack.push_back(new_paint_layer(ui.layers, kKind));
    layers_changed(s, FieldState::Final);
}

void add_picture_layer(Shell& s, RecipeSource source) {
    std::vector<RecipeLayer>& layers = state().paint.edit.recipe.layers;
    RecipeLayer               layer;
    layer.name = source_name(source.kind);
    layer.colour = std::move(source);
    g.layer = layers.size();
    layers.push_back(std::move(layer));
    layers_changed(s, FieldState::Final);
}

void set_mask(Shell& s, std::optional<RecipeSource> mask) {
    state().paint.edit.recipe.layers[g.layer].mask = std::move(mask);
    layers_changed(s, FieldState::Final);
}

std::optional<RecipeSource> source_from_file(Shell& s) {
    const std::filesystem::path file = pick_image_file();
    if (file.empty()) return std::nullopt;
    Result<std::string> stored = ui::add_recipe_source(s.controller, file);
    if (!stored.has_value()) {
        message(s, error_text(stored.diagnostics()));
        return std::nullopt;
    }
    RecipeSource source = new_recipe_source(SourceKind::Image);
    source.image = std::move(stored.value());
    return source;
}

template <SourceKind kKind>
void add_source_layer(Shell& s) { add_picture_layer(s, new_recipe_source(kKind)); }
template <SourceKind kKind>
void add_source_mask(Shell& s) { set_mask(s, new_recipe_source(kKind)); }

void add_entries(Shell&, std::vector<MenuEntry>& out) {
    if (!on_picture()) {
        const auto no_pictures = [](const Shell&) -> const char* { return state().layers.maps.empty() ? "This material has no pictures of its own." : nullptr; };
        out.push_back({.icon = ICON_LC_SQUARE, .label = "Colour", .run = add_whole_layer<LayerKind::Colour>});
        out.push_back({.icon = ICON_LC_BLEND, .label = "Gradient", .run = add_whole_layer<LayerKind::Gradient>});
        out.push_back({.icon = ICON_LC_CLOUD, .label = "Noise", .run = add_whole_layer<LayerKind::Noise>});
        out.push_back({.icon = ICON_LC_BRUSH, .label = "Worn edges", .run = add_whole_layer<LayerKind::EdgeWear>});
        out.push_back({.icon = ICON_LC_IMAGE, .label = "One of its pictures", .run = add_whole_layer<LayerKind::Texture>, .unavailable = no_pictures});
        out.push_back({.icon = ICON_LC_IMAGE, .label = "One channel of a picture", .run = add_whole_layer<LayerKind::TextureChannel>, .unavailable = no_pictures});
        return;
    }
    out.push_back({.icon = ICON_LC_IMAGE, .label = "Picture from a file...", .run = [](Shell& s) {
                       if (std::optional<RecipeSource> source = source_from_file(s)) add_picture_layer(s, std::move(*source));
                   }});
    out.push_back({.icon = ICON_LC_SQUARE, .label = "Colour", .run = add_source_layer<SourceKind::Solid>});
    out.push_back({.icon = ICON_LC_BLEND, .label = "Gradient", .run = add_source_layer<SourceKind::LinearGradient>});
    out.push_back({.icon = ICON_LC_BLEND, .label = "Round gradient", .run = add_source_layer<SourceKind::RadialGradient>});
    out.push_back({.icon = ICON_LC_CLOUD, .label = "Noise", .run = add_source_layer<SourceKind::Noise>});
    out.push_back({.icon = ICON_LC_GRID_2X2, .label = "Checker", .run = add_source_layer<SourceKind::Checker>});
    out.push_back({.icon = ICON_LC_IMAGE, .label = "The picture as it is now",
                   .run = [](Shell& s) { add_picture_layer(s, new_recipe_source(SourceKind::StockMap, state().paint.format->bound_texture)); },
                   .unavailable = [](const Shell&) -> const char* { return state().paint.format && state().paint.format->bound_texture != 0 ? nullptr : "There is no picture here yet."; }});
}

void set_whole_mask(Shell& s, u64 map) {
    const std::vector<LayerMapChoice>& maps = state().layers.maps;
    if (map >= maps.size()) return;
    state().layers.stack[g.layer].mask = maps[map].resource;
    layers_changed(s, FieldState::Final);
}

void mask_entries(Shell&, std::vector<MenuEntry>& out) {
    out.push_back({.label = "Show it everywhere", .run = [](Shell& s) { edit_layers(s, [](auto& layers) { layers[g.layer].mask.reset(); }); }});
    out.push_back({});
    if (!on_picture()) {
        const std::vector<LayerMapChoice>& maps = state().layers.maps;
        out.push_back({.label = std::ranges::any_of(maps, [](const LayerMapChoice& m) { return m.resource.has_value(); }) ? "Where this picture is light"
                                                                                                                       : "Give the material a picture of yours to mask with"});
        for (std::size_t i = 0; i < maps.size(); ++i) {
            if (maps[i].resource) out.push_back({.icon = ICON_LC_IMAGE, .label = maps[i].label, .run_item = set_whole_mask, .item = i});
        }
        return;
    }
    out.push_back({.icon = ICON_LC_IMAGE, .label = "Picture from a file...", .run = [](Shell& s) {
                       if (std::optional<RecipeSource> source = source_from_file(s)) set_mask(s, std::move(source));
                   }});
    out.push_back({.icon = ICON_LC_BLEND, .label = "Gradient", .run = add_source_mask<SourceKind::LinearGradient>});
    out.push_back({.icon = ICON_LC_BLEND, .label = "Round gradient", .run = add_source_mask<SourceKind::RadialGradient>});
    out.push_back({.icon = ICON_LC_CLOUD, .label = "Noise", .run = add_source_mask<SourceKind::Noise>});
    out.push_back({.icon = ICON_LC_GRID_2X2, .label = "Checker", .run = add_source_mask<SourceKind::Checker>});
    out.push_back({.icon = ICON_LC_SQUARE, .label = "One shade", .run = add_source_mask<SourceKind::Solid>});
}

void move_layer(Shell& s, std::size_t to) {
    edit_layers(s, [&](auto& layers) {
        to = std::min(to, layers.size() - 1);
        auto moved = std::move(layers[g.layer]);
        layers.erase(layers.begin() + static_cast<std::ptrdiff_t>(g.layer));
        layers.insert(layers.begin() + static_cast<std::ptrdiff_t>(to), std::move(moved));
    });
    g.layer = to;
}

void order_entries(Shell&, std::vector<MenuEntry>& out) {
    const auto on_top = [](const Shell&) -> const char* { return g.layer + 1 >= layer_count() ? "It is on top already." : nullptr; };
    const auto at_bottom = [](const Shell&) -> const char* { return g.layer == 0 ? "It is at the bottom already." : nullptr; };
    out.push_back({.label = "To the top", .run = [](Shell& s) { move_layer(s, layer_count() - 1); }, .unavailable = on_top});
    out.push_back({.label = "Up", .run = [](Shell& s) { move_layer(s, g.layer + 1); }, .unavailable = on_top});
    out.push_back({.label = "Down", .run = [](Shell& s) { move_layer(s, g.layer - 1); }, .unavailable = at_bottom});
    out.push_back({.label = "To the bottom", .run = [](Shell& s) { move_layer(s, 0); }, .unavailable = at_bottom});
}

void duplicate_layer(Shell& s) {
    edit_layers(s, [](auto& layers) {
        const auto copy = layers[g.layer];
        layers.insert(layers.begin() + static_cast<std::ptrdiff_t>(g.layer) + 1, copy);
    });
    ++g.layer;
}

void delete_layer(Shell& s) {
    edit_layers(s, [](auto& layers) { layers.erase(layers.begin() + static_cast<std::ptrdiff_t>(g.layer)); });
    if (g.layer > 0) --g.layer;   // follow_stack settles an empty stack
}

void select_users(Shell& s) {
    const std::vector<ActorId> users = material_user_actors(s.controller, state().model.graph->summary.key);
    if (users.empty()) return message(s, "Only an imported model uses this material.");
    s.controller.select(users, ui::SelectMode::Replace);
    show_map(s);
}

using SavedMaterials = std::shared_ptr<const std::vector<ui::LibraryEntry>>;

void pick_saved(Shell& s, const char* title, void (*picked)(Shell&, const ui::LibraryEntry&)) {
    ChooseSpec     spec;
    SavedMaterials saved;
    if (const auto& index = state().library.index) saved = std::make_shared<const std::vector<ui::LibraryEntry>>(index->entries().begin(), index->entries().end());
    spec.title = title;
    spec.empty = "Nothing saved yet. Save to Library keeps a material for other maps.";
    for (std::size_t i = 0; saved && i < saved->size(); ++i) {
        const ui::LibraryEntry& e = (*saved)[i];
        spec.rows.push_back({.key = i, .name = e.name, .where = e.scope == ui::LibraryScope::Project ? "This project" : "My library", .icon = ICON_LC_PALETTE});
    }
    spec.on_pick = [saved, picked](Shell& shell, u64 key) {
        if (key < saved->size()) picked(shell, (*saved)[key]);
    };
    choose(s, std::move(spec));
}

void use_saved(Shell& s, const ui::LibraryEntry& e) {
    if (!e.fits) return message(s, e.why);
    use_saved_material(s.controller, state(), e);
}

void delete_saved(Shell& s, const ui::LibraryEntry& e) {
    AskSpec question;
    question.title = "Delete " + e.name + "?";
    question.text = "It goes from the library. Maps that already use it keep theirs. Undo can't bring it back.";
    question.yes = "Delete";
    question.danger = true;
    question.on_yes = [file = e.file](Shell& shell, const std::string&) {
        const Status removed = ui::remove_from_library(shell.controller, file);
        if (!removed.ok()) message(shell, error_text(removed.diagnostics()));
        state().library.next_scan = 0.0;
    };
    ask(s, std::move(question));
}

const char* importing(const Shell&) { return state().library.import ? "Another material is still opening." : nullptr; }

void more_entries(Shell&, std::vector<MenuEntry>& out) {
    out.push_back({.icon = ICON_LC_MOUSE_POINTER_2, .label = "Select what uses it", .run = select_users, .unavailable = [](const Shell&) -> const char* {
                       return has_graph() && state().model.graph->summary.users > 0 ? nullptr : "Nothing in the map uses this material.";
                   }});
    out.push_back({});
    out.push_back({.label = "Use a saved material...", .run = [](Shell& s) { pick_saved(s, "Pick a saved material", use_saved); }, .unavailable = importing});
    out.push_back({.label = "Delete a saved material...", .run = [](Shell& s) { pick_saved(s, "Delete a saved material", delete_saved); }});
    out.push_back({});
    out.push_back({.label = "Open a material file...", .run = import_material_file, .unavailable = importing});
    out.push_back({.label = "Save as a material file...", .run = [](Shell& s) { export_material_file(s, state().shown); },
                   .unavailable = [](const Shell&) -> const char* { return has_graph() ? nullptr : "This material can't be read."; }});
}

void draw_save(Shell&) {
    MaterialEditorUi& ui = state();
    if (text_field(kit::label("Name"), ui.save_name)) ui.save_overwrite_offered = false;
    static const std::array<ui::UserText, 2> kPlaces{"This project", "My library, for every map"};
    int now = 0;
    if (choice_field(kit::label("Keep it in"), kPlaces, ui.save_scope, now)) {
        ui.save_scope = now;
        ui.save_overwrite_offered = false;
    }
    if (ui.save_overwrite_offered) kit::TextWrapped("There is a saved material with this name already.");
    else if (!ui.refusal.empty()) kit::TextColored(to_vec4(tok::warn), kit::format("%s", ui.refusal.c_str()));
}

void draw_save_footer(Shell& s) {
    MaterialEditorUi& ui = state();
    const auto        close = [&] {
        ui.save_overwrite_offered = false;
        ui.refusal.clear();
        close_window(s);
    };
    if (kit::Button("Cancel")) return close();
    ImGui::SameLine();
    const bool replace = ui.save_overwrite_offered;
    if (!kit::Button(ui::shown_text(replace ? "Replace it" : "Save"), kit::Kind::Primary)) return;
    if (!save_material_to_library(s.controller, ui, replace)) return;
    message(s, "Saved " + ui.save_name + ".");
    close();
}

const WindowRegistration kSaveWindow{{.id = kSave, .title = "Save this material", .size = {460, 0}, .body = draw_save, .footer = draw_save_footer}};

const BarRegistration kAdd{{.id = "bar.paint.add", .bar = Bar::Paint, .group = 0, .order = 1, .icon = ICON_LC_PLUS, .label = "Add layer", .entries = add_entries, .unavailable = needs_room}};
const BarRegistration kMask{{.id = "bar.paint.mask", .bar = Bar::Paint, .group = 0, .order = 2, .icon = ICON_LC_CIRCLE_DASHED, .label = "Mask", .entries = mask_entries, .unavailable = needs_layer}};
const BarRegistration kDuplicate{{.id = "bar.paint.duplicate", .bar = Bar::Paint, .group = 1, .order = 1, .icon = ICON_LC_COPY, .label = "Duplicate", .run = duplicate_layer, .unavailable = duplicate_blocked}};
const BarRegistration kDelete{{.id = "bar.paint.delete", .bar = Bar::Paint, .group = 1, .order = 2, .icon = ICON_LC_TRASH_2, .label = "Delete", .run = delete_layer, .unavailable = needs_layer}};
const BarRegistration kOrder{{.id = "bar.paint.order", .bar = Bar::Paint, .group = 1, .order = 3, .icon = ICON_LC_LAYERS, .label = "Order", .entries = order_entries, .unavailable = needs_layer}};
const BarRegistration kSaveButton{{.id = "bar.paint.save", .bar = Bar::Paint, .group = 2, .order = 1, .icon = ICON_LC_BOOKMARK, .label = "Save to Library",
                                   .run = [](Shell& s) { open_window(s, kSave); },
                                   .unavailable = [](const Shell&) -> const char* { return has_graph() ? nullptr : "This material can't be read."; }}};
const BarRegistration kMore{{.id = "bar.paint.more", .bar = Bar::Paint, .group = 2, .order = 2, .icon = ICON_LC_ELLIPSIS, .label = "More", .entries = more_entries}};

constexpr float kSideBySide = 560;   // from this width the layers stand beside the picked one's settings

}  // namespace

void draw_paint_layers(Shell& s) {
    MaterialEditorUi& ui = state();
    RecipeSink*       sink = recipe_sink(s);
    g.no_renderer = sink == nullptr;
    sync_material_editor(s.controller, ui, sink, s.content_revision);
    poll_surface_jobs(s);
    if (!has_graph()) return kit::EmptyState(ICON_LC_PALETTE, "This material can't be painted", ui::shown_text(ui.model.error.c_str()));
    follow_stack();
    draw_button_bar(s, Bar::Paint);
    ImGui::Spacing();
    if (ImGui::GetContentRegionAvail().x < px(kSideBySide)) {
        draw_stack(s);
        ImGui::Spacing();
        draw_layer_fields(s);
        draw_pictures(s);
        return;
    }
    ImGui::BeginChild("stack", ImVec2(px(272), 0));   // as wide as the two pictures
    kit::ReserveScrollbar();
    draw_stack(s);
    ImGui::Spacing();
    draw_pictures(s);
    ImGui::EndChild();
    ImGui::SameLine(0, px(14));
    ImGui::BeginChild("layer");
    kit::ReserveScrollbar();
    draw_layer_fields(s);
    ImGui::EndChild();
}
}  // namespace echo::shell

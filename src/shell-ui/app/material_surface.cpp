#include "material_surface.hpp"
#include "ui_test_hooks.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <limits>

#include <ui/preflight.hpp>
#include <ui/object_names.hpp>
#include <imgui.h>

namespace echo::shell {
namespace {

using ui::MaterialPass;
using ui::Socket;
using ui::SocketKind;

SurfaceMutant g_mutant = SurfaceMutant::None;

constexpr std::array<MaterialPass, 5> kPasses{MaterialPass::Opaque, MaterialPass::Cutout, MaterialPass::Translucent,
                                              MaterialPass::Additive, MaterialPass::Glass};

// The layers a fix-it can be offered for, and what it asks the capability index for. Alpha's fix is its pass list.
struct LayerWant {
    ui::LayerId layer;
    u32         want;
    const char* button;
};
constexpr std::array<LayerWant, 4> kFixits{{
    {ui::LayerId::Base, ui::kCapColour, "Find a game material with a colour..."},
    {ui::LayerId::Normal, ui::kCapNormalMap, "Find a game material with a normal map..."},
    {ui::LayerId::Surface, ui::kCapRough, "Find a game material with roughness..."},
    {ui::LayerId::Emission, ui::kCapGlow, "Find a game material that glows..."},
}};

const char* pass_phrase(MaterialPass p) noexcept {
    switch (p) {
        case MaterialPass::Opaque: return "opaque";
        case MaterialPass::Cutout: return "cut out";
        case MaterialPass::Translucent: return "see-through";
        case MaterialPass::Additive: return "glowing";
        case MaterialPass::Glass: return "as glass";
        case MaterialPass::Other: break;
    }
    return "another way";
}

template <class Diagnostics>
std::string sentence_of(const Diagnostics& diagnostics) {
    std::string out;
    for (const Diagnostic& d : diagnostics) {
        if (!out.empty()) out += ' ';
        out += d.message;
    }
    return out;
}

template <class Diagnostics>
std::string_view first_code(const Diagnostics& diagnostics) {
    const auto first = std::begin(diagnostics);
    return first == std::end(diagnostics) ? std::string_view{} : std::string_view(first->code);
}


// A socket's ImGui id: its name, or its key's kind and value.
void push_socket_id(const ui::EditedSocket& id) {
    if (!id.key()) return ImGui::PushID(id.name().c_str());
    const u64 parts[2] = {static_cast<u64>(id.key()->kind), id.key()->value};
    ImGui::PushID(reinterpret_cast<const char*>(parts), reinterpret_cast<const char*>(parts) + sizeof parts);
}

// A socket row as the trace records it: a curated socket's name, else the label it is drawn with.
std::string_view row_name(const Socket& s) { return s.id.key() ? std::string_view(s.label) : std::string_view(s.id.name()); }

std::string_view stock_name(const ui::EditorController& c, u64 key) { return c.session().names().lookup(key); }

f32 to_srgb(f32 linear) {
    const f32 c = std::clamp(linear, 0.f, 1.f);
    return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.f / 2.4f) - 0.055f;
}
f32 to_linear(f32 srgb) {
    const f32 c = std::clamp(srgb, 0.f, 1.f);
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

void muted(std::string_view text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    kit::TextWrapped(kit::format("%.*s", static_cast<int>(text.size()), text.data()));
    ImGui::PopStyleColor();
}

void warning(std::string_view text) {
    if (text.empty()) return;
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.62f, 0.3f, 1.f));
    kit::TextWrapped(kit::format("%.*s", static_cast<int>(text.size()), text.data()));
    ImGui::PopStyleColor();
}

// A disabled row's why, right under the row (I-2: a greyed control always says why).
void reason(SurfaceTrace* trace, const std::string& why) {
    if (why.empty() || g_mutant == SurfaceMutant::DropWhy) return;
    muted(why);
    if (trace != nullptr && ImGui::GetItemRectSize().y > 0.f) trace->reasons.push_back(why);
}

void note_line(SurfaceTrace* trace, const std::string& text) {
    if (text.empty()) return;
    muted(text);
    if (trace != nullptr && ImGui::GetItemRectSize().y > 0.f) trace->notes.push_back(text);
}

void trace_row(SurfaceTrace* trace, std::string_view row) {
    if (trace != nullptr) trace->rows.emplace_back(row);
}

int resize_string(ImGuiInputTextCallbackData* data) {
    if (data->EventFlag == ImGuiInputTextFlags_CallbackResize) {
        auto* text = static_cast<std::string*>(data->UserData);
        text->resize(static_cast<std::size_t>(data->BufTextLen));
        data->Buf = text->data();
    }
    return 0;
}

bool input_string(const char* label, const char* hint, std::string& text) {
    return kit::InputTextWithHint(kit::gated_label(label), kit::opt_text(hint), text.data(), text.capacity() + 1, ImGuiInputTextFlags_CallbackResize, resize_string, &text);
}

void remember(SurfaceUi& ui, const Status& status) {
    if (status.ok()) ui.refusal.clear();
    else ui.refusal = sentence_of(status.diagnostics());
}

// MAT.LOOK.SHINY_MOVING beside Metal, with the fix the Issues panel offers.
void shiny_moving_row(ui::EditorController& c, SurfaceUi& ui) {
    warning(ui::kShinyMovingNote);
    if (ui.trace != nullptr) ui.trace->notes.emplace_back(ui::kShinyMovingNote);
    if (kit::Button("Make it matte", kit::Kind::Secondary, kit::Size::Sm)) remember(ui, ui::make_matte(c, ui.graph->summary.key));
    if (ImGui::IsItemHovered()) kit::SetTooltip("Metal 0, Roughness 0.6: the colour shows instead of the room.");
}

// suggest() takes tens of ms, and only a change of base, pass or layers in use (or a new index) changes its answer.
void refresh_fixits(ui::EditorController& c, SurfaceUi& ui) {
    std::shared_ptr<const ui::MaterialCapabilityIndex> index = ui::capability_index(c);
    const ui::MaterialGraph& g = *ui.graph;
    const std::array<u64, 4> key{static_cast<u64>(ui.shown), g.summary.base, static_cast<u64>(g.summary.pass), ui::caps_in_use(g)};
    if (key == ui.fixit_key && index == ui.fixit_index) return;
    ui.fixit_key = key;
    ui.fixit_index = std::move(index);
    ui.fixits.clear();
    for (const LayerWant& w : kFixits) {
        const auto layer = std::ranges::find(ui.layers, w.layer, &ui::Layer::id);
        if (layer == ui.layers.end() || layer->drawable || layer->sockets.empty()) continue;
        LayerFixit fix{w.layer, w.want, {}};
        if (ui.fixit_index) fix.offers = ui::suggest(c, ui.shown, w.want, 3);
        ui.fixits.push_back(std::move(fix));
    }
}

void rebuild(ui::EditorController& c, SurfaceUi& ui, ResourceId id, u64 revision) {
    if (id != ui.shown) {
        ui.lossy_pass.reset();
        ui.preset_rebase.reset();
        ui.refusal.clear();
        ui.label_active = false;
    }
    ui.shown = id;
    ui.revision = revision;
    Result<ui::MaterialGraph> graph = ui::material_graph(c, id);
    if (!graph.has_value()) {
        ui.graph.reset();
        ui.error = sentence_of(graph.diagnostics());
        return;
    }
    ui.error.clear();
    ui.graph = std::move(graph.value());
    // The game multiplies or offsets these by the surface map (U-3), so the slider alone can mislead.
    char line[192];
    const ui::EffectiveValue metal = ui::effective_metal(c, *ui.graph);
    ui.metal_note.clear();
    if (metal.known) {
        std::snprintf(line, sizeof line, "= %.2f metal in game (map %.2f + %.2f). ", metal.effective, metal.map_mean, metal.shown);
        ui.metal_note = line;
    }
    if (metal.known && metal.effective >= 0.5f) {
        ui.metal_note += "Metal reflects the room instead of the colour: on a moving object with low roughness it looks like a mirror.";
    }
    const ui::EffectiveValue rough = ui::effective_roughness(c, *ui.graph);
    ui.roughness_note.clear();
    if (rough.known) {
        std::snprintf(line, sizeof line, "= %.2f roughness in game (%.2f x map %.2f)", rough.effective, rough.shown, rough.map_mean);
        ui.roughness_note = line;
    }
    const std::vector<ui::ProbeLitUse> probe_lit = ui::probe_lit_materials(c.document(), ui.unbaked);
    ui.shiny_moving = std::ranges::any_of(probe_lit, [id](const ui::ProbeLitUse& use) { return use.material == id; })
                      && ui::shiny_metal(c, *ui.graph);
    ui::MaterialSummary unnamed = ui.graph->summary;
    unnamed.label.clear();
    ui.empty_name = display_label(c, unnamed);
    if (!ui.label_active) ui.label = ui.graph->summary.label;
    ui.layers = ui::material_layers(*ui.graph);
    refresh_fixits(c, ui);
}

void write_map(ui::EditorController& c, SurfaceUi& ui, const Socket& s, u64 key) {
    ui.write.id = s.id;
    ui.write.value.reset();
    ui.write.texture.reset();
    ui.write.texture_key = key;
    remember(ui, ui::set_material(c, ui.shown, std::span<const ui::SocketWrite>(&ui.write, 1)));
    ui.write.texture_key.reset();
}

void reset_value(ui::EditorController& c, SurfaceUi& ui, const Socket& s) {
    ui.write.id = s.id;
    ui.write.value.reset();
    ui.write.texture.reset();
    remember(ui, ui::set_material(c, ui.shown, std::span<const ui::SocketWrite>(&ui.write, 1)));
}

void change_pass(ui::EditorController& c, SurfaceUi& ui, MaterialPass pass, bool drop) {
    const Status status = ui::rebase_material(c, ui.shown, pass, drop);
    if (!status.ok() && first_code(status.diagnostics()) == "MAT.REBASE.DROPS") {
        ui.lossy_pass = pass;
        ui.refusal = sentence_of(status.diagnostics());
        return;
    }
    ui.lossy_pass.reset();
    remember(ui, status);
}

void tooltip_for(const Socket& s) {
    if (!ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) return;
    if (s.enabled) kit::SetTooltip(kit::format("Writes %s", s.backing.c_str()));
    else kit::SetTooltip(kit::format("%s", s.why.c_str()));
}

void pass_row(ui::EditorController& c, SurfaceUi& ui, const ui::MaterialGraph& g, const Socket& s) {
    const auto current = static_cast<MaterialPass>(static_cast<int>(s.value[0]));
    ImGui::PushID("pass");
    kit::BeginDisabled(!s.enabled, "why.material.read_only");
    if (kit::BeginCombo(kit::label("Pass"), kit::opt_text(pass_label(current)))) {
        for (const MaterialPass p : kPasses) {
            const bool offered = std::ranges::find(g.passes, p) != g.passes.end();
            if (kit::Selectable(kit::label(pass_label(p)), p == current, kit::EnabledIf{offered, "why.list.pass_not_offered"}) && p != current) {
                change_pass(c, ui, p, false);
            }
            if (!offered) {
                ImGui::SameLine();
                kit::TextDisabled(kit::format("No game material draws this shader %s.", pass_phrase(p)));
            }
        }
        ImGui::EndCombo();
    }
    kit::EndDisabled();
    tooltip_for(s);
    if (!s.enabled) reason(ui.trace, s.why);
    if (ui.lossy_pass) {
        if (kit::Button("Change anyway...")) change_pass(c, ui, *ui.lossy_pass, true);
        ImGui::SameLine();
        if (kit::Button("Keep the pass")) {
            ui.lossy_pass.reset();
            ui.refusal.clear();
        }
    }
    trace_row(ui.trace, row_name(s));
    ImGui::PopID();
}

// HDR colours (glow) edit as a hue in sRGB plus a linear intensity, so values above 1 survive an edit.
bool colour_widget(const Socket& s, std::array<f32, 4>& next) {
    const f32 scale = std::max({1.f, s.value[0], s.value[1], s.value[2]});
    float srgb[3] = {to_srgb(s.value[0] / scale), to_srgb(s.value[1] / scale), to_srgb(s.value[2] / scale)};
    bool changed = kit::ColorEdit3(kit::label(s.label.c_str()), srgb, ImGuiColorEditFlags_Float);
    f32 intensity = scale;
    if (scale > 1.f || s.max > 1.f) {
        changed |= kit::DragFloat(kit::label("Intensity"), &intensity, 0.01f, 1.f, std::max(s.max, scale), "%.2f");
    }
    for (int k = 0; k < 3; ++k) next[static_cast<std::size_t>(k)] = to_linear(srgb[k]) * std::max(intensity, 1.f);
    return changed;
}

void value_row(ui::EditorController& c, SurfaceUi& ui, Socket& s) {
    push_socket_id(s.id);
    std::array<f32, 4> next = s.value;
    bool changed = false;
    // Pass and flag sockets change only by Rebase, so a flag is shown, never written.
    kit::BeginDisabled(!s.enabled || s.kind == SocketKind::Flag, "why.material.read_only");
    if (s.kind == SocketKind::Colour) {
        changed = colour_widget(s, next);
    } else if (s.kind == SocketKind::Flag) {
        bool on = s.value[0] != 0.f;
        kit::Checkbox(kit::label(s.label.c_str()), &on);
    } else if (s.count <= 1 && s.max > s.min) {
        changed = kit::SliderFloat(kit::label(s.label.c_str()), &next[0], s.min, s.max, "%.3f",
                                     s.log_scale ? ImGuiSliderFlags_Logarithmic : ImGuiSliderFlags_None);
    } else {
        changed = kit::DragScalarN(kit::label(s.label.c_str()), ImGuiDataType_Float, next.data(), std::max<int>(s.count, 1), 0.01f);
    }
    kit::EndDisabled();
    tooltip_for(s);
    if (s.enabled && s.kind != SocketKind::Flag && ImGui::BeginPopupContextItem("reset")) {
        if (kit::MenuItem(kit::label("Reset to the game material's value"))) reset_value(c, ui, s);
        ImGui::EndPopup();
    }
    if (changed && s.enabled && s.kind != SocketKind::Flag) {
        surface_write(c, ui, s, next);
        // The graph is not rebuilt mid-drag; the widget shows the value it just wrote.
        if (ui.refusal.empty()) s.value = next;
    }
    if (!s.enabled) reason(ui.trace, s.why);
    if (s.enabled && s.id == "metal") note_line(ui.trace, ui.metal_note);
    if (s.enabled && s.id == "metal" && ui.shiny_moving) shiny_moving_row(c, ui);
    if (s.enabled && s.id == "roughness") note_line(ui.trace, ui.roughness_note);
    trace_row(ui.trace, row_name(s));
    ImGui::PopID();
}

std::string_view texture_name(const ui::EditorController& c, const Socket& s) {
    if (!s.bound) return "the game material's own map";
    if (const std::string_view name = stock_name(c, s.bound->value); !name.empty()) return name;
    return s.bound->kind == ui::SocketKeyKind::Map ? "a texture of the game" : "your own texture";
}

}  // namespace

bool texture_has_file(const ui::EditorController& c, const ui::SocketId& bound) {
    if (bound.kind != ui::SocketKeyKind::Tex) return false;
    const ui::TextureSources& sources = c.texture_sources();
    const auto at = std::ranges::find(sources, bound.value, &ui::TextureSource::texture);
    return at != sources.end() && !at->file.empty();
}

namespace {

void texture_row(ui::EditorController& c, SurfaceUi& ui, const Socket& s) {
    push_socket_id(s.id);
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted(kit::text(s.label.c_str()));
    tooltip_for(s);
    ImGui::SameLine();
    const std::string_view shown = texture_name(c, s);
    kit::TextDisabled(kit::format("%.*s", static_cast<int>(shown.size()), shown.data()));
    const std::optional<u64> input = s.id.key() && s.id.key()->kind == ui::SocketKeyKind::Tex ? std::optional<u64>(s.id.key()->value) : std::nullopt;
    kit::BeginDisabled(!s.enabled || !input, "why.material.map_fixed");
    if (kit::Button("Replace...", kit::Kind::Secondary, kit::Size::Sm)) ui.request = SurfaceRequest{SurfaceRequest::Kind::ReplaceFile, ui.shown, ui.graph->summary.key, *input};
    if (ImGui::IsItemHovered()) kit::SetTooltip("Pick an image file for this map.");
    ImGui::SameLine();
    if (kit::Button("Use map texture...", kit::Kind::Secondary, kit::Size::Sm)) {
        ui.map_choices = c.map_textures(s.role);
        ImGui::OpenPopup("maps");
    }
    ImGui::SameLine();
    if (kit::Button("Save as PNG", kit::Kind::Secondary, kit::Size::Sm)) ui.request = SurfaceRequest{SurfaceRequest::Kind::SavePng, ui.shown, ui.graph->summary.key, *input};
    if (s.bound) {
        ImGui::SameLine();
        if (kit::Button("Reset", kit::Kind::Secondary, kit::Size::Sm)) {
            remember(ui, c.reset_material_texture({ui.graph->summary.key, ui.shown}, codecs::EditScope::Everywhere, Symbol64{*input}));
        }
        if (texture_has_file(c, *s.bound)) {
            ImGui::SameLine();
            if (kit::Button("Reload", kit::Kind::Secondary, kit::Size::Sm)) ui.request = SurfaceRequest{SurfaceRequest::Kind::Reload, ui.shown, ui.graph->summary.key, *input};
            if (ImGui::IsItemHovered()) kit::SetTooltip("Read this map's image file again.");
        }
    }
    kit::EndDisabled();
    if (ImGui::BeginPopup("maps")) {
        if (ui.map_choices.empty()) muted("No material in this level binds a texture of this kind.");
        for (std::size_t i = 0; i < ui.map_choices.size(); ++i) {
            const u64 key = ui.map_choices[i];
            const std::string_view name = stock_name(c, key);
            char text[96];
            if (name.empty()) std::snprintf(text, sizeof text, "%s", kit::IdName(key).c_str());
            else std::snprintf(text, sizeof text, "%.*s", static_cast<int>(name.size()), name.data());
            ImGui::PushID(static_cast<int>(i));
            if (kit::Selectable(kit::label(ui::plain_stored_name(text, c.session().names()).c_str()))) write_map(c, ui, s, key);
            if (ImGui::IsItemHovered()) kit::SetTooltip(kit::format("%s", text));
            ImGui::PopID();
        }
        ImGui::EndPopup();
    }
    if (!s.enabled) reason(ui.trace, s.why);
    trace_row(ui.trace, row_name(s));
    ImGui::PopID();
}

void socket_row(ui::EditorController& c, SurfaceUi& ui, const ui::MaterialGraph& g, Socket& s) {
    if (s.kind == SocketKind::Pass) pass_row(c, ui, g, s);
    else if (s.kind == SocketKind::Texture) texture_row(c, ui, s);
    else value_row(c, ui, s);
}

// Drawn only when the index returned a drawable fix (P-1); with none, the layer's rows say why and nothing more.
void fixit_row(ui::EditorController& c, SurfaceUi& ui, const ui::Layer& layer) {
    const auto want = std::ranges::find(kFixits, layer.id, &LayerWant::layer);
    if (want == kFixits.end()) return;
    const auto fix = std::ranges::find(ui.fixits, layer.id, &LayerFixit::layer);
    const bool offered = fix != ui.fixits.end() && !fix->offers.empty();
    if (!offered && g_mutant != SurfaceMutant::FixitWithoutSuggestion) return;
    if (kit::Button(ui::shown_text(want->button), kit::Kind::Secondary, kit::Size::Sm)) ImGui::OpenPopup("fixit");
    trace_row(ui.trace, "fixit:" + layer.label);
    if (!ImGui::BeginPopup("fixit")) return;
    if (offered) {
        for (const ui::Suggestion& s : fix->offers) {
            ImGui::PushID(&s);
            char line[192];
            std::snprintf(line, sizeof line, "%s  (%s%s)", s.name.c_str(), pass_label(s.pass), s.reach == ui::BaseReach::OtherLevels ? ", another level" : "");
            if (kit::Selectable(kit::label(line))) remember(ui, ui::rebase_material_to(c, ui.shown, s.base, s.pass));
            if (ImGui::IsItemHovered()) {
                std::string tip = "Keeps:";
                for (const ui::SuggestedSocket& kept : s.carried) tip += " " + kept.label;
                if (!s.dropped.empty()) {
                    tip += "\nDrops:";
                    for (const ui::SuggestedSocket& lost : s.dropped) tip += " " + lost.label;
                }
                kit::SetTooltip(kit::format("%s", tip.c_str()));
            }
            ImGui::PopID();
        }
    }
    ImGui::EndPopup();
}

void layer_rows(ui::EditorController& c, SurfaceUi& ui, ui::MaterialGraph& g) {
    const bool flat = g_mutant == SurfaceMutant::FlatSockets;
    if (flat) {
        for (Socket& s : g.sockets) socket_row(c, ui, g, s);
    }
    // What this material can't use goes last, in one closed group, when the caller asks for it.
    std::vector<std::size_t> unusable;
    const auto row_or_later = [&](std::size_t i) {
        if (ui.unusable_last && !g.sockets[i].enabled) unusable.push_back(i);
        else socket_row(c, ui, g, g.sockets[i]);
    };
    for (const ui::Layer& layer : ui.layers) {
        if (ui.unusable_last && layer.sockets.empty() && layer.drawable && !layer.in_use) continue;
        ImGui::PushID(static_cast<int>(layer.id));
        trace_row(ui.trace, "layer:" + layer.label);
        if (layer.id == ui::LayerId::Advanced) {
            if (!layer.sockets.empty()) {
                if (ui.open_advanced) ImGui::SetNextItemOpen(true, ImGuiCond_Once);
                if (kit::TreeNode(kit::label("Advanced"))) {
                    for (const std::size_t i : layer.sockets) {
                        if (!flat) row_or_later(i);
                    }
                    ImGui::TreePop();
                }
            }
            ImGui::PopID();
            continue;
        }
        kit::SubHeading(ui::shown_text(layer.label.c_str()));
        if (layer.in_use) {
            ImGui::SameLine();
            if (kit::Button("Reset layer", kit::Kind::Secondary, kit::Size::Sm)) remember(ui, ui::set_layer_off(c, ui.shown, layer.id));
            if (ImGui::IsItemHovered()) kit::SetTooltip("Back to the game material's own values and maps for this layer (one undo step).");
        }
        if (layer.sockets.empty()) muted("This game shader has no controls here.");
        if (!flat) {
            for (const std::size_t i : layer.sockets) row_or_later(i);
        }
        if (!layer.drawable) fixit_row(c, ui, layer);
        ImGui::PopID();
    }
    if (flat) return;
    // In no layer: "Both sides", read-only, whose why says the game draws only fronts (F8).
    std::vector<bool> in_layer(g.sockets.size());
    for (const ui::Layer& layer : ui.layers) {
        for (const std::size_t i : layer.sockets) in_layer[i] = true;
    }
    for (std::size_t i = 0; i < g.sockets.size(); ++i) {
        if (!in_layer[i]) row_or_later(i);
    }
    if (unusable.empty()) return;
    char title[64];
    std::snprintf(title, sizeof title, "Not used by this material (%zu)###unusable", unusable.size());
    if (kit::TreeNode(kit::label(title))) {
        for (const std::size_t i : unusable) socket_row(c, ui, g, g.sockets[i]);
        ImGui::TreePop();
    }
}

void preset_menu(ui::EditorController& c, SurfaceUi& ui) {
    const std::span<const ui::MaterialPreset> presets = ui::material_presets();
    if (kit::Button("Preset...", kit::Kind::Secondary, kit::Size::Sm)) ImGui::OpenPopup("presets");
    if (ImGui::BeginPopup("presets")) {
        for (std::size_t i = 0; i < presets.size(); ++i) {
            const ui::MaterialPreset& p = presets[i];
            if (kit::Selectable(kit::label(p.name))) {
                const ui::PresetPlan plan = ui::plan_preset(c, ui.shown, p);
                ui.preset_rebase.reset();
                if (!plan.possible) {
                    ui.refusal = plan.why;
                } else if (plan.rebase) {
                    ui.preset_rebase = i;
                    ui.preset_plan = plan.why;
                } else {
                    remember(ui, ui::apply_preset(c, ui.shown, p, false));
                }
            }
            if (ImGui::IsItemHovered()) kit::SetTooltip(kit::format("%s", p.hint));
        }
        ImGui::EndPopup();
    }
    if (!ui.preset_rebase) return;
    muted(ui.preset_plan);
    if (kit::Button("Apply anyway")) {
        remember(ui, ui::apply_preset(c, ui.shown, presets[*ui.preset_rebase], true));
        ui.preset_rebase.reset();
    }
    ImGui::SameLine();
    if (kit::Button("Cancel")) ui.preset_rebase.reset();
}

}  // namespace

const char* origin_label(ui::MaterialOrigin o) noexcept {
    switch (o) {
        case ui::MaterialOrigin::Custom: return "Your own";
        case ui::MaterialOrigin::Imported: return "Imported";
        case ui::MaterialOrigin::Converted: return "Converted";
    }
    return "Your own";
}

std::vector<ui::MaterialSummary> library_rows(const ui::EditorController& c) {
    std::vector<ui::MaterialSummary> rows = ui::project_materials(c);
    if (g_mutant == SurfaceMutant::LibraryCustomsOnly) std::erase_if(rows, [](const ui::MaterialSummary& m) { return m.origin != ui::MaterialOrigin::Custom; });
    return rows;
}

std::vector<ActorId> material_user_actors(const ui::EditorController& c, u64 key) {
    std::vector<ActorId> ids;
    ids.reserve(c.document().actors.size());
    for (const model::Actor& a : c.document().actors) ids.push_back(a.id);
    const std::vector<std::vector<ui::EditorController::PropMaterialSlot>> slots = c.prop_material_slots(ids);
    std::vector<ActorId> users;
    for (std::size_t i = 0; i < ids.size() && i < slots.size(); ++i) {
        if (std::ranges::any_of(slots[i], [&](const ui::EditorController::PropMaterialSlot& s) { return s.material == key; })) users.push_back(ids[i]);
    }
    return users;
}

std::optional<ActorId> picture_target(const ui::EditorController& c, std::span<const ActorId> selected, u64 key) {
    if (g_mutant == SurfaceMutant::PictureAnyUser) {
        const std::vector<ActorId> users = material_user_actors(c, key);
        return users.empty() ? std::nullopt : std::optional(users.front());
    }
    const std::vector<std::vector<ui::EditorController::PropMaterialSlot>> slots = c.prop_material_slots(selected);
    for (std::size_t i = 0; i < selected.size() && i < slots.size(); ++i) {
        if (std::ranges::any_of(slots[i], [&](const ui::EditorController::PropMaterialSlot& s) { return s.material == key; })) return selected[i];
    }
    return std::nullopt;
}

std::string copy_label(const ui::EditorController& c, const ui::MaterialSummary& of) {
    std::vector<std::string> taken;
    for (const ui::MaterialSummary& m : ui::project_materials(c)) taken.push_back(display_label(c, m));
    return ui::numbered_material_name(display_label(c, of), taken);
}

const char* pass_label(MaterialPass p) noexcept {
    switch (p) {
        case MaterialPass::Opaque: return "Opaque";
        case MaterialPass::Cutout: return "Cut out";
        case MaterialPass::Translucent: return "See-through";
        case MaterialPass::Additive: return "Glowing";
        case MaterialPass::Glass: return "Glass";
        case MaterialPass::Other: break;
    }
    return "Other";
}

std::string display_label(const ui::EditorController& c, const ui::MaterialSummary& m) {
    if (!m.label.empty()) return m.label;
    if (m.origin == ui::MaterialOrigin::Imported) {   // what its file calls it; a shape's and an unpainted model's have no name
        for (const ui::ImportSource& source : c.import_sources())
            for (const auto& [material, name] : source.materials)
                if (material == m.key && !name.empty() && name != "default") return name;
        return "Plain material";
    }
    const std::string_view base = stock_name(c, m.base);
    if (!base.empty()) return "Copy of " + ui::plain_object_name(base);
    const std::string unnamed = kit::IdName(m.base);   // "unnamed reference #7": the number tells such copies apart
    const std::size_t number = unnamed.find('#');
    return number == std::string::npos ? "Copy of a game material" : "Copy of game material " + unnamed.substr(number + 1);
}

void set_surface_mutant(SurfaceMutant mutant) noexcept { g_mutant = mutant; }

void surface_write(ui::EditorController& c, SurfaceUi& ui, const Socket& s, const std::array<f32, 4>& value) {
    if (g_mutant == SurfaceMutant::DirectWrite) {
        c.end_material_edit();   // the plant: each frame lands as its own entry, as a write outside the gesture does
    } else if (!ui.gesture || !c.material_edit_open()) {
        c.begin_material_edit();
        ui.gesture = true;
    }
    ui.write.id = s.id;
    ui.write.value = value;
    ui.write.texture.reset();
    remember(ui, ui::set_material(c, ui.shown, std::span<const ui::SocketWrite>(&ui.write, 1)));
}

void draw_surface(ui::EditorController& c, SurfaceUi& ui, ResourceId id, u64 revision, std::span<const ActorId> unbaked) {
    if (ui.gesture && !ImGui::IsAnyItemActive() && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        c.end_material_edit();
        ui.gesture = false;
    }
    const bool unbaked_changed = !std::ranges::equal(unbaked, ui.unbaked);
    if (id != ui.shown || ((revision != ui.revision || unbaked_changed) && !ui.gesture)) {
        if (unbaked_changed) ui.unbaked.assign(unbaked.begin(), unbaked.end());
        rebuild(c, ui, id, revision);
    }

    ImGui::PushID(static_cast<int>(id));
    kit::SubHeading("Surface");
    if (!ui.graph) {
        reason(ui.trace, ui.error);
        ImGui::PopID();
        return;
    }
    ui::MaterialGraph& g = *ui.graph;

    input_string("Name", ui.empty_name.c_str(), ui.label);
    ui.label_active = ImGui::IsItemActive();
    if (ImGui::IsItemDeactivatedAfterEdit() && ui.label != g.summary.label) remember(ui, ui::rename_material(c, id, ui.label));
    if (ImGui::IsItemHovered()) kit::SetTooltip("Only the editor shows this name; the game never sees it.");

    kit::TextDisabled(kit::format(g.summary.users == 1 ? "%s material, on %u object" : "%s material, on %u objects", origin_label(g.summary.origin), g.summary.users));
    if (ImGui::IsItemHovered()) {
        kit::SetTooltip(kit::format("%s\n%s%s%s", g.shader_line.c_str(), g.summary.preview_exact ? "The editor shows it as the game does." : "The editor shows it roughly.",
                                    g.preview_note.empty() ? "" : "\n", g.preview_note.c_str()));
    }
    ImGui::SameLine();
    preset_menu(c, ui);
    note_line(ui.trace, g.summary.note);
    note_line(ui.trace, g.preview_note);
    note_line(ui.trace, g.row_note);

    if (!ui.fixit_index) refresh_fixits(c, ui);   // the index is built on a worker; its fixes appear when it lands
    layer_rows(c, ui, g);
    warning(ui.refusal);
    ImGui::PopID();
}

bool assign_checked(ui::EditorController& c, std::span<const ui::AssignTarget> targets, ResourceId id, codecs::EditScope scope,
                    std::string& refusal) {
    for (const ui::TargetFit& fit : ui::assignment_fit(c, targets, id)) {
        if (!fit.fits) {
            refusal = fit.why.empty() ? fit.code : fit.why;
            return false;
        }
    }
    const Status status = ui::assign_material(c, targets, id, scope);
    if (status.ok()) refusal.clear();
    else refusal = sentence_of(status.diagnostics());
    return status.ok();
}

Status edit_for_objects(ui::EditorController& c, std::span<const ActorId> actors, const std::function<Status()>& edit) {
    const std::vector<ActorId> now(c.selection().actors().begin(), c.selection().actors().end());
    if (std::ranges::equal(now, actors)) return edit();
    const std::vector<LightId> lights(c.selection().lights().begin(), c.selection().lights().end());
    c.select(actors, ui::SelectMode::Replace);
    const Status done = edit();
    c.select(now, ui::SelectMode::Replace);
    for (const LightId light : lights) c.select_light(light, true);
    return done;
}

std::optional<ResourceId> create_from_dialog(ui::EditorController& c, NewMaterialUi& d, const ui::MaterialSource& from) {
    const ui::CreateMaterial request{from, d.label};
    if (d.targets.empty() || g_mutant == SurfaceMutant::NoAction) {
        Result<ResourceId> made = ui::create_material(c, request);
        if (!made.has_value()) {
            d.refusal = sentence_of(made.diagnostics());
            return std::nullopt;
        }
        if (!d.targets.empty() && !assign_checked(c, d.targets, made.value(), d.scope, d.refusal)) return std::nullopt;
        d.refusal.clear();
        d.created = made.value();
        return d.created;
    }
    // Create and assign are one undo entry; a misfit found after the create rolls the create back too.
    ui::MaterialAction action(c, "New material");
    Result<ResourceId> made = ui::create_material(c, request);
    if (!made.has_value()) {
        d.refusal = sentence_of(made.diagnostics());
        return std::nullopt;
    }
    if (!assign_checked(c, d.targets, made.value(), d.scope, d.refusal)) return std::nullopt;
    action.commit();
    d.created = made.value();
    return d.created;
}

void open_new_material(NewMaterialUi& d, std::vector<ui::AssignTarget> targets, codecs::EditScope scope) {
    d.targets = std::move(targets);
    d.scope = scope;
    d.open_requested = true;
    d.label.clear();
    d.refusal.clear();
    d.picked_stock.reset();
    d.picked_custom.reset();
    d.built_revision = ~u64{0};
}

namespace {

int reach_rank(ui::BaseReach reach) { return static_cast<int>(reach); }

void build_dialog(ui::EditorController& c, NewMaterialUi& d, u64 revision) {
    d.built_revision = revision;
    d.stock.clear();
    d.customs.clear();
    d.picked_stock.reset();
    d.picked_custom.reset();
    for (ui::MaterialSummary& m : ui::stock_material_catalog(c, "", std::numeric_limits<std::size_t>::max())) {
        NewMaterialUi::Entry e{std::move(m), {}, {}};
        e.name = e.summary.label;
        e.lower = e.name;
        std::ranges::transform(e.lower, e.lower.begin(), [](char ch) { return static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); });
        d.stock.push_back(std::move(e));
    }
    std::ranges::stable_sort(d.stock, [](const NewMaterialUi::Entry& a, const NewMaterialUi::Entry& b) {
        if (a.summary.reach != b.summary.reach) return reach_rank(a.summary.reach) < reach_rank(b.summary.reach);
        return a.summary.users > b.summary.users;
    });
    const std::shared_ptr<const ui::MaterialCapabilityIndex> index = ui::capability_index(c);
    d.presets = ui::preset_offers(index.get());
    d.presets_indexed = index != nullptr;
    for (ui::MaterialSummary& m : ui::project_materials(c)) {
        NewMaterialUi::Entry e{std::move(m), {}, {}};
        e.name = display_label(c, e.summary);
        d.customs.push_back(std::move(e));
    }
    d.shown_pass = -1;
}

void refilter(NewMaterialUi& d) {
    std::array<char, 96> needle{};
    std::size_t length = 0;
    for (; length + 1 < needle.size() && d.search[length] != '\0'; ++length) {
        needle[length] = static_cast<char>(std::tolower(static_cast<unsigned char>(d.search[length])));
    }
    const std::string_view wanted(needle.data(), length);
    if (wanted == d.shown_search && d.pass_filter == d.shown_pass && d.this_level_only == d.shown_level) return;
    d.shown_search.assign(wanted);
    d.shown_pass = d.pass_filter;
    d.shown_level = d.this_level_only;
    d.shown.clear();
    for (u32 i = 0; i < d.stock.size(); ++i) {
        const NewMaterialUi::Entry& e = d.stock[i];
        if (d.pass_filter > 0 && e.summary.pass != kPasses[static_cast<std::size_t>(d.pass_filter - 1)]) continue;
        if (d.this_level_only && e.summary.reach != ui::BaseReach::ThisLevel) continue;
        if (!wanted.empty() && e.lower.find(wanted) == std::string::npos) continue;
        d.shown.push_back(i);
    }
    if (d.picked_stock && std::ranges::find(d.shown, *d.picked_stock) == d.shown.end()) d.picked_stock.reset();
}

void finish(ui::EditorController& c, NewMaterialUi& d, const ui::MaterialSource& from) {
    if (create_from_dialog(c, d, from)) ImGui::CloseCurrentPopup();
}

// Create (and, with targets, assign) in one undo entry, or nothing written.
void finish_preset(ui::EditorController& c, NewMaterialUi& d, const ui::MaterialPreset& p) {
    ui::MaterialAction action(c, "New material");
    Result<ResourceId> made = ui::create_from_preset(c, p, d.label);
    if (!made.has_value()) {
        d.refusal = sentence_of(made.diagnostics());
        return;
    }
    if (!d.targets.empty() && !assign_checked(c, d.targets, made.value(), d.scope, d.refusal)) return;
    action.commit();
    d.refusal.clear();
    d.created = made.value();
    ImGui::CloseCurrentPopup();
}

void presets_tab(ui::EditorController& c, NewMaterialUi& d) {
    float name_column = ImGui::GetFontSize() * 8.f;
    for (const ui::PresetOffer& offer : d.presets) name_column = std::max(name_column, kit::ButtonWidth(offer.preset->name));
    muted("Each preset starts from a game material that draws it, with the preset's values set.");
    for (std::size_t i = 0; i < d.presets.size(); ++i) {
        const ui::PresetOffer& offer = d.presets[i];
        const ui::MaterialPreset& p = *offer.preset;
        ImGui::PushID(static_cast<int>(i));
        kit::BeginDisabled(!offer.entry, "why.material.preset_unavailable");
        const float row_x = ImGui::GetCursorPosX();
        const bool  clicked = kit::Button(ui::shown_text(p.name));
        kit::EndDisabled();
        ImGui::SameLine(row_x + name_column + ImGui::GetStyle().ItemSpacing.x);
        if (offer.entry) {
            kit::TextDisabled(kit::format("%s", p.hint));
            note_line(d.trace, offer.note);
        } else {
            ImGui::NewLine();
            reason(d.trace, offer.why);
        }
        if (d.trace != nullptr) d.trace->rows.push_back(std::string("preset:") + p.name);
        ImGui::PopID();
        if (clicked) {
            finish_preset(c, d, p);
            break;
        }
    }
}

void stock_tab(ui::EditorController& c, NewMaterialUi& d) {
    const float em = ImGui::GetFontSize();
    ImGui::SetNextItemWidth(em * 12.f);
    kit::InputTextWithHint(kit::label("##search"), "Search names", d.search.data(), d.search.size());
    ImGui::SameLine();
    ImGui::SetNextItemWidth(em * 8.f);
    static const ui::UserText kPassFilterItems[] = {"Any pass", "Opaque", "Cut out", "See-through", "Glowing", "Glass"};
    kit::Combo(kit::label("##pass"), &d.pass_filter, kPassFilterItems);
    ImGui::SameLine();
    kit::Checkbox(kit::label("This level only"), &d.this_level_only);
    refilter(d);
    if (d.stock.empty()) muted("No game materials to list: open a level first.");

    ImGui::BeginChild("stock", ImVec2(0.f, em * 15.f), ImGuiChildFlags_Borders);
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(d.shown.size()));
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            const u32 index = d.shown[static_cast<std::size_t>(row)];
            const NewMaterialUi::Entry& e = d.stock[index];
            const bool blocked = !d.targets.empty() && e.summary.reach == ui::BaseReach::NotIndexed;
            ImGui::PushID(static_cast<int>(index));
            const kit::SelectableFlags flags = ImGuiSelectableFlags_AllowDoubleClick;
            if (kit::Selectable(kit::label(e.name.c_str()), d.picked_stock == index, kit::EnabledIf{!blocked, "why.list.stock_blocked", ui::shown_text(e.summary.note)}, flags)) {
                d.picked_stock = index;
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                    ui::MaterialSource from;
                    from.stock = e.summary.key;
                    finish(c, d, from);
                }
            }
            if (!blocked && !e.summary.note.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) kit::SetTooltip(kit::format("%s", e.summary.note.c_str()));
            ImGui::SameLine(em * 20.f);
            const char* reach = e.summary.reach == ui::BaseReach::ThisLevel     ? ""
                                : e.summary.reach == ui::BaseReach::OtherLevels ? ", another level"
                                                                                : ", can't go on props";
            kit::TextDisabled(kit::format("%s%s", pass_label(e.summary.pass), reach));
            if (d.trace != nullptr) d.trace->rows.push_back("stock:" + e.name);
            ImGui::PopID();
        }
    }
    ImGui::EndChild();

    const NewMaterialUi::Entry* picked = d.picked_stock ? &d.stock[*d.picked_stock] : nullptr;
    const bool blocked = picked != nullptr && !d.targets.empty() && picked->summary.reach == ui::BaseReach::NotIndexed;
    if (picked != nullptr) {
        kit::TextUnformatted(kit::text(picked->name.c_str()));
        ImGui::SameLine();
        kit::TextDisabled(kit::format("%s, preview %s", pass_label(picked->summary.pass), picked->summary.preview_exact ? "exact" : "approximate"));
        if (blocked) reason(d.trace, picked->summary.note);
        else note_line(d.trace, picked->summary.note);
    }
    kit::BeginDisabled(picked == nullptr || blocked, "why.material.pick_first");
    if (kit::Button("Create")) {
        ui::MaterialSource from;
        from.stock = picked->summary.key;
        finish(c, d, from);
    }
    kit::EndDisabled();
}

void copy_tab(ui::EditorController& c, NewMaterialUi& d) {
    const float em = ImGui::GetFontSize();
    if (d.customs.empty()) {
        muted("No custom materials in this project yet.");
        return;
    }
    ImGui::BeginChild("customs", ImVec2(0.f, em * 15.f), ImGuiChildFlags_Borders);
    if (d.customs.empty()) kit::EmptyState(nullptr, "No custom values", "This material sets none of its own values.");
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(d.customs.size()));
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            const auto index = static_cast<std::size_t>(row);
            const NewMaterialUi::Entry& e = d.customs[index];
            ImGui::PushID(row);
            if (kit::Selectable(kit::label(e.name.c_str()), d.picked_custom == index)) d.picked_custom = index;
            ImGui::SameLine(em * 20.f);
            kit::TextDisabled(kit::format("%s, used by %u", pass_label(e.summary.pass), e.summary.users));
            if (d.trace != nullptr) d.trace->rows.push_back("custom:" + e.name);
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
    const NewMaterialUi::Entry* picked = d.picked_custom ? &d.customs[*d.picked_custom] : nullptr;
    kit::BeginDisabled(picked == nullptr, "why.material.pick_first");
    if (kit::Button("Make a copy")) {
        ui::MaterialSource from;
        from.custom = picked->summary.id;
        finish(c, d, from);
    }
    if (!d.targets.empty()) {
        ImGui::SameLine();
        if (kit::Button("Use this one") && assign_checked(c, d.targets, picked->summary.id, d.scope, d.refusal)) ImGui::CloseCurrentPopup();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) kit::SetTooltip("Put this material on the slot as it is, without a copy.");
    }
    kit::EndDisabled();
}

bool tab(NewMaterialUi& d, int index, const char* name) {
    const bool open = kit::BeginTabItem(kit::label(name), nullptr, d.force_tab == index ? ImGuiTabItemFlags_SetSelected : 0);
    if (open && d.trace != nullptr) d.trace->rows.push_back(std::string("tab:") + name);
    return open;
}

}  // namespace

void draw_new_material(ui::EditorController& c, NewMaterialUi& d, u64 revision) {
    if (d.open_requested) {
        ImGui::OpenPopup("New material");
        d.open_requested = false;
    }
    const float em = ImGui::GetFontSize();
    ImGui::SetNextWindowSize(ImVec2(em * 38.f, em * 32.f), ImGuiCond_Appearing);
    ECHO_TEST_OPEN("New material");
    if (!kit::BeginPopupModal(kit::label("New material"))) return;
    if (d.built_revision != revision) {
        build_dialog(c, d, revision);
    } else if (!d.presets_indexed) {
        if (const std::shared_ptr<const ui::MaterialCapabilityIndex> index = ui::capability_index(c)) {
            d.presets = ui::preset_offers(index.get());
            d.presets_indexed = true;
        }
    }

    input_string("Name", "optional: an empty name shows \"Copy of\" and the game material", d.label);
    if (!d.targets.empty()) muted("Creates the material and puts it on the slot, as one undo step.");
    if (ImGui::BeginTabBar("from")) {
        if (tab(d, 0, "Start simple")) {
            presets_tab(c, d);
            ImGui::EndTabItem();
        }
        if (tab(d, 1, "Game materials")) {
            stock_tab(c, d);
            ImGui::EndTabItem();
        }
        if (tab(d, 2, "Copy of")) {
            copy_tab(c, d);
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    d.force_tab = -1;
    warning(d.refusal);
    if (kit::Button("Close")) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

}  // namespace echo::shell

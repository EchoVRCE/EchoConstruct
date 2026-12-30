#include "material_editor_view.hpp"

#include <echo/foundation/primitives.hpp>
#include <ui/app_jobs.hpp>
#include <ui/material_capability.hpp>
#include <ui/material_api.hpp>
#include <ui/object_names.hpp>
#include <ui/stock_copy.hpp>
#include <echo/importers/texture_tint.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <future>

#include <imgui.h>

#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

using ui::Control;
using ui::ControlKind;
using ui::MaterialPass;
using ui::Socket;
using importers::BlendOp;
using importers::RecipeLayer;
using importers::RecipeSource;
using importers::SourceKind;

MaterialEditorTrace* g_trace = nullptr;
ui::MaterialSchema (*g_schema_source)(const ui::MaterialGraph&) = nullptr;
ui::QuestMaterialPlan (*g_quest_source)(const ui::EditorController&, ResourceId) = nullptr;
u32 (*g_quest_world_source)() = nullptr;
EditorMutant g_mutant = EditorMutant::None;
std::size_t  g_model_builds = 0;

constexpr std::array<MaterialPass, 5> kPasses{MaterialPass::Opaque, MaterialPass::Cutout, MaterialPass::Translucent,
                                              MaterialPass::Additive, MaterialPass::Glass};
const std::array<ui::UserText, 8> kBlendNames{"Normal", "Multiply", "Screen", "Overlay", "Add", "Subtract", "Darken", "Lighten"};
constexpr std::array<u32, 6> kSizes{0, 256, 512, 1024, 2048, 4096};
constexpr ImVec4 kWarn{0.95f, 0.62f, 0.3f, 1.f};
constexpr ImVec4 kInfo{0.45f, 0.7f, 0.95f, 1.f};
constexpr ImVec4 kGood{0.45f, 0.8f, 0.5f, 1.f};

struct Feature { u32 cap; const char* label; };
constexpr std::array<Feature, 7> kFeatures{{
    {ui::kCapBaseMap, "Colour map"}, {ui::kCapNormalMap, "Bumps"}, {ui::kCapGlow, "Glow"}, {ui::kCapGlowMap, "Glow map"},
    {ui::kCapSeeThrough, "See-through"}, {ui::kCapCutoff, "Cut-out"}, {ui::kCapTiling, "Tiling"},
}};

const char* pass_name(MaterialPass p) noexcept {
    switch (p) {
    case MaterialPass::Opaque: return "Opaque";
    case MaterialPass::Cutout: return "Cut-out";
    case MaterialPass::Translucent: return "See-through";
    case MaterialPass::Additive: return "Additive";
    case MaterialPass::Glass: return "Glass";
    case MaterialPass::Other: return "Other";
    }
    return "Other";
}

std::string sentence_of(std::span<const Diagnostic> diagnostics) {
    std::string out;
    for (const Diagnostic& d : diagnostics) {
        if (!out.empty()) out += ' ';
        out += d.message;
    }
    return out;
}

bool has_code(std::span<const Diagnostic> diagnostics, std::string_view code) {
    return std::ranges::any_of(diagnostics, [code](const Diagnostic& d) { return d.code == code; });
}


std::optional<u64> map_input_of(const Socket& s) {
    if (!s.id.key() || s.id.key()->kind != ui::SocketKeyKind::Tex) return std::nullopt;
    return s.id.key()->value;
}

f32 to_srgb(f32 linear) {
    const f32 c = std::clamp(linear, 0.f, 1.f);
    return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.f / 2.4f) - 0.055f;
}
f32 to_linear(f32 srgb) {
    const f32 c = std::clamp(srgb, 0.f, 1.f);
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

void muted(const char* text) {
    if (*text == '\0') return;
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    kit::TextWrapped(kit::text(text));
    ImGui::PopStyleColor();
}
void muted(const std::string& text) { muted(text.c_str()); }

void coloured(const ImVec4& colour, std::string_view text) {
    if (text.empty()) return;
    ImGui::PushStyleColor(ImGuiCol_Text, colour);
    kit::TextWrapped(kit::format("%.*s", static_cast<int>(text.size()), text.data()));
    ImGui::PopStyleColor();
}

int resize_string(ImGuiInputTextCallbackData* data) {
    if (data->EventFlag == ImGuiInputTextFlags_CallbackResize) {
        auto* text = static_cast<std::string*>(data->UserData);
        text->resize(static_cast<std::size_t>(data->BufTextLen));
        data->Buf = text->data();
    }
    return 0;
}

bool input_string(const char* label, std::string& text) {
    return kit::InputText(kit::gated_label(label), text.data(), text.capacity() + 1, ImGuiInputTextFlags_CallbackResize, resize_string, &text);
}

void remember(MaterialEditorUi& ui, const Status& status) {
    if (status.ok()) ui.refusal.clear();
    else ui.refusal = sentence_of(status.diagnostics());
}

ui::QuestMaterialPlan quest_plan_of(const ui::EditorController& c, ResourceId id) {
    return g_quest_source != nullptr ? g_quest_source(c, id) : ui::quest_material_plan(c, id);
}

u32 quest_world_now() { return g_quest_world_source != nullptr ? g_quest_world_source() : ui::quest_world_generation(); }

const char* chip_of(ui::QuestLossKind kind) noexcept {
    switch (kind) {
    case ui::QuestLossKind::Converted: return "Quest: converted";
    case ui::QuestLossKind::Clipped: return "Quest: clipped";
    case ui::QuestLossKind::MapLost: return "Quest: map dropped";
    case ui::QuestLossKind::Ignored: return "Quest: ignored";
    }
    return "Quest";
}

std::string binding_words(const ui::EditorController& c, const ui::SocketId& binding);
std::string bound_map_facts(const ui::EditorController& c, const ui::SocketId& binding);

void build_model(const ui::EditorController& c, MaterialEditorUi& ui, ResourceId id, u64 revision) {
    ++g_model_builds;
    EditorModel& m = ui.model;
    const bool another = id != m.material;
    if (another) {
        ui.lossy_pass.reset();
        ui.refusal.clear();
        ui.notice.clear();
        ui.label_active = false;
        ui.offers.clear();
        ui.save_overwrite_offered = false;
        ui.paint = PaintUi{};
        // Each material paints with a baker of its own: a second commit would drop the one still running.
        if (ui.layers.baker != nullptr && ui.layers.baker->commit_pending()) ui.layers.landing.push_back(ui.layers.baker);
        ui.layers.baker.reset();
    }
    m.material = id;
    m.revision = revision;
    Result<ui::MaterialGraph> graph = ui::material_graph(c, id);
    if (!graph.has_value()) {
        m.graph.reset();
        m.schema = {};
        m.rows.clear();
        m.error = sentence_of(graph.diagnostics());
        return;
    }
    m.error.clear();
    const bool same_names = m.graph && ui.save_name == m.graph->summary.label;   // the library name follows a rename until it's typed over
    m.graph = std::move(graph.value());
    m.schema = g_schema_source != nullptr ? g_schema_source(*m.graph) : ui::material_schema(*m.graph);
    m.quest_world = quest_world_now();
    m.quest = quest_plan_of(c, id);
    m.quest_stand_in = m.quest.stand_in_label.empty() ? std::string() : "as " + m.quest.stand_in_label;
    m.quest_marked = m.quest.losses.empty() ? std::string()
                                            : "(" + std::to_string(m.quest.losses.size()) + (m.quest.losses.size() == 1 ? " control marked)" : " controls marked)");
    m.uv_plan = ui::material_uv_plan(c, id);
    m.uv = ui::material_uv(c, id);
    PaintLayersUi& layers = ui.layers;
    if (layers.baker == nullptr || !layers.baker->busy()) layers.stack = ui::material_paint_layers(c, id);
    layers.maps.clear();
    layers.has_target = {};
    for (const Socket& s : m.graph->sockets) {
        if (s.kind != ui::SocketKind::Texture || !s.enabled) continue;
        for (const std::size_t channel : {std::size_t{0}, std::size_t{1}})
            if (const std::optional<ui::MapTarget> t = ui::map_target_of(s.role, channel)) layers.has_target[static_cast<std::size_t>(*t)] = true;
        if (!s.bound) continue;
        LayerMapChoice& choice = layers.maps.emplace_back();
        choice.label = s.label;
        choice.texture = s.bound->value;
        if (s.bound->kind == ui::SocketKeyKind::Tex)
            for (const model::Resource& r : c.document().resources)
                if (r.kind == model::ResourceKind::Texture && static_cast<u64>(r.name) == s.bound->value) choice.resource = r.id;
    }
    m.rows.assign(m.schema.controls.size(), EditorRow{});
    for (std::size_t i = 0; i < m.schema.controls.size(); ++i) {
        const Control& control = m.schema.controls[i];
        EditorRow& row = m.rows[i];
        if (control.unit.empty()) std::snprintf(row.format.data(), row.format.size(), "%%.3f");
        else std::snprintf(row.format.data(), row.format.size(), "%%.3f %.12s", control.unit.c_str());
        if (control.socket >= m.graph->sockets.size()) continue;
        const Socket& sock = m.graph->sockets[control.socket];
        if (control.kind == ControlKind::Map)
            row.map_words = sock.bound ? binding_words(c, *sock.bound) + bound_map_facts(c, *sock.bound) : std::string("the look's own map");
        row.quest = ui::quest_loss_of(m.quest, sock.id);
        if (row.quest != nullptr) row.quest_chip = chip_of(row.quest->kind);
    }
    if (!ui.label_active) {
        ui.label = m.graph->summary.label;
        if (ui.save_name.empty() || another || same_names) ui.save_name = ui.label;
    }
}

Socket* socket_of(EditorModel& m, const Control& control) {
    if (!m.graph || control.socket >= m.graph->sockets.size()) return nullptr;
    return &m.graph->sockets[control.socket];
}

void trace_control(const Control& control) {
    if (g_trace == nullptr) return;
    if (control.enabled || control.why.empty()) g_trace->controls.push_back(control.label);
    else g_trace->controls.push_back(control.label + "|" + control.why);
}

void tooltip(const Control& control) {
    if (!ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) return;
    if (!control.enabled && !control.why.empty()) kit::SetTooltip(kit::format("%s", control.why.c_str()));
    else if (!control.help.empty()) kit::SetTooltip(kit::format("%s", control.help.c_str()));
}

void quest_chip(const EditorRow& row, const Socket* s) {
    if (row.quest == nullptr) return;
    ImGui::SameLine();
    const bool info = row.quest->kind == ui::QuestLossKind::Converted;
    kit::TextColored(info ? kInfo : kWarn, kit::text(row.quest_chip.c_str()));
    if (ImGui::IsItemHovered()) kit::SetTooltip(kit::text(row.quest->sentence.c_str()));
    if (g_trace != nullptr && s != nullptr) g_trace->quest_marks.push_back(ui::saved_text(s->id));
}

void end_gesture_if_released(ui::EditorController& c, MaterialEditorUi& ui) {
    if (ui.gesture && !ImGui::IsAnyItemActive() && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        c.end_material_edit();
        ui.gesture = false;
    }
}

void begin_gesture(ui::EditorController& c, MaterialEditorUi& ui) {
    if (!ui.gesture || !c.material_edit_open()) {
        c.begin_material_edit();
        ui.gesture = true;
    }
}

void write_value(ui::EditorController& c, MaterialEditorUi& ui, Socket& s, const std::array<f32, 4>& value) {
    begin_gesture(c, ui);
    ui.write.id = s.id;
    ui.write.value = value;
    ui.write.texture.reset();
    remember(ui, ui::set_material(c, ui.model.material, std::span<const ui::SocketWrite>(&ui.write, 1)));
    // The model is not rebuilt mid-drag: the widget shows the value it just wrote.
    if (ui.refusal.empty()) s.value = value;
}

// As material_surface.hpp's, which this window draws without.
bool texture_has_file(const ui::EditorController& c, const ui::SocketId& bound) {
    if (bound.kind != ui::SocketKeyKind::Tex) return false;
    const ui::TextureSources& sources = c.texture_sources();
    const auto at = std::ranges::find(sources, bound.value, &ui::TextureSource::texture);
    return at != sources.end() && !at->file.empty();
}

void write_map(ui::EditorController& c, MaterialEditorUi& ui, const Socket& s, u64 key) {
    ui.write.id = s.id;
    ui.write.value.reset();
    ui.write.texture.reset();
    ui.write.texture_key = key;
    remember(ui, ui::set_material(c, ui.model.material, std::span<const ui::SocketWrite>(&ui.write, 1)));
    ui.write.texture_key.reset();
}

void reset_socket(ui::EditorController& c, MaterialEditorUi& ui, const Socket& s) {
    ui.write.id = s.id;
    ui.write.value.reset();
    ui.write.texture.reset();
    remember(ui, ui::set_material(c, ui.model.material, std::span<const ui::SocketWrite>(&ui.write, 1)));
}

bool colour_edit(const Control& control, const Socket& s, std::array<f32, 4>& next, bool hdr) {
    const f32 scale = hdr ? std::max({1.f, s.value[0], s.value[1], s.value[2]}) : 1.f;
    float srgb[3] = {to_srgb(s.value[0] / scale), to_srgb(s.value[1] / scale), to_srgb(s.value[2] / scale)};
    bool changed = kit::ColorEdit3(kit::label(control.label.c_str()), srgb, ImGuiColorEditFlags_Float);
    f32 intensity = scale;
    if (hdr) changed |= kit::DragFloat(kit::label("Brightness"), &intensity, 0.02f, 1.f, std::max({control.max, scale, 1.f}), "%.2fx");
    for (std::size_t k = 0; k < 3; ++k) next[k] = to_linear(srgb[k]) * std::max(intensity, 1.f);
    return changed;
}

void open_paint(ui::EditorController& c, MaterialEditorUi& ui, std::size_t control);
void paint_panel(ui::EditorController& c, MaterialEditorUi& ui, RecipeSink* sink);

// A socket's binding as the row shows it: a game map by its name, or one of the project's images.
std::string binding_words(const ui::EditorController& c, const ui::SocketId& binding) {
    if (binding.kind == ui::SocketKeyKind::Map) return ui::map_texture_name(c, binding.value);
    if (binding.kind != ui::SocketKeyKind::Tex) return "a texture of this material";
    const std::string_view name = c.session().names().lookup(binding.value);
    return name.empty() ? std::string("your own texture") : std::string(name);
}

// A game texture's size, format and memory, after its name on the bound row.
std::string bound_map_facts(const ui::EditorController& c, const ui::SocketId& binding) {
    if (binding.kind != ui::SocketKeyKind::Map) return {};
    const std::string facts = ui::map_texture_facts(c, binding.value);
    return facts.empty() ? facts : " (" + facts + ")";
}

void map_row(ui::EditorController& c, MaterialEditorUi& ui, RecipeSink* sink, std::size_t index, const Control& control, Socket& s) {
    const EditorModel& m = ui.model;
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted(kit::text(control.label.c_str()));
    tooltip(control);
    ImGui::SameLine();
    kit::TextDisabled(kit::text(m.rows[index].map_words.c_str()));
    const std::optional<u64> input = map_input_of(s);
    kit::BeginDisabled(!control.enabled || !input, "why.material.map_fixed");
    if (kit::Button("Replace...", kit::Kind::Secondary, kit::Size::Sm)) ui.request = EditorRequest{EditorRequest::Kind::ReplaceMap, m.material, m.graph->summary.key, *input};
    if (ImGui::IsItemHovered()) kit::SetTooltip("Pick an image file for this map.");
    ImGui::SameLine();
    if (kit::Button("Use map texture...", kit::Kind::Secondary, kit::Size::Sm)) {
        ui.map_choices = c.map_textures(s.role);
        ImGui::OpenPopup("maps");
    }
    ImGui::SameLine();
    const bool painting = ui.paint.control == index;
    if (kit::Button(ui::shown_text(painting && !ui.layers_view ? "Close layers" : "Paint..."), kit::Kind::Secondary, kit::Size::Sm)) {
        if (painting && !ui.layers_view) ui.paint = PaintUi{};
        else if (!painting) open_paint(c, ui, index);
        if (ui.layers_view) ui.request = EditorRequest{EditorRequest::Kind::ShowLayers, m.material, 0, 0};
    }
    if (ImGui::IsItemHovered()) kit::SetTooltip("Build this map from layers: images, colours, gradients, noise, with blends and masks.");
    ImGui::SameLine();
    if (kit::Button("Save PNG", kit::Kind::Secondary, kit::Size::Sm)) ui.request = EditorRequest{EditorRequest::Kind::SaveMapPng, m.material, m.graph->summary.key, *input};
    if (s.bound) {
        ImGui::SameLine();
        if (kit::Button("Reset", kit::Kind::Secondary, kit::Size::Sm)) {
            remember(ui, c.reset_material_texture({m.graph->summary.key, m.material}, codecs::EditScope::Everywhere, Symbol64{*input}));
        }
        if (texture_has_file(c, *s.bound)) {
            ImGui::SameLine();
            if (kit::Button("Reload", kit::Kind::Secondary, kit::Size::Sm)) ui.request = EditorRequest{EditorRequest::Kind::ReloadMap, m.material, m.graph->summary.key, *input};
            if (ImGui::IsItemHovered()) kit::SetTooltip("Read this map's image file again.");
        }
    }
    kit::EndDisabled();
    if (ImGui::BeginPopup("maps")) {
        if (ui.map_choices.empty()) muted("No material in this level binds a texture of this kind.");
        for (std::size_t i = 0; i < ui.map_choices.size(); ++i) {
            const u64 key = ui.map_choices[i];
            ImGui::PushID(static_cast<int>(i));
            const std::string game_name = ui::map_texture_name(c, key);
            if (kit::Selectable(kit::label(ui::plain_stored_name(game_name, c.session().names()).c_str()))) write_map(c, ui, s, key);
            if (ImGui::IsItemHovered()) kit::SetTooltip(kit::format("%s", game_name.c_str()));
            const std::string facts = ui::map_texture_facts(c, key);
            if (!facts.empty()) {
                ImGui::SameLine();
                kit::TextDisabled(kit::format("%s", facts.c_str()));
            }
            ImGui::PopID();
        }
        ImGui::EndPopup();
    }
    if (painting && !ui.layers_view) paint_panel(c, ui, sink);
}

void control_row(ui::EditorController& c, MaterialEditorUi& ui, RecipeSink* sink, std::size_t index) {
    EditorModel& m = ui.model;
    const Control& control = m.schema.controls[index];
    const EditorRow& row = m.rows[index];
    Socket* s = socket_of(m, control);
    ImGui::PushID(static_cast<int>(index));
    trace_control(control);
    if (control.kind == ControlKind::Info || s == nullptr) {
        kit::TextUnformatted(kit::text(control.label.c_str()));
        tooltip(control);
        if (!control.help.empty()) muted(control.help);
        if (!control.why.empty()) muted(control.why);
        ImGui::PopID();
        return;
    }
    if (control.kind == ControlKind::Map) {
        map_row(c, ui, sink, index, control, *s);
        quest_chip(row, s);
        if (!control.enabled) muted(control.why);
        ImGui::PopID();
        return;
    }
    std::array<f32, 4> next = s->value;
    bool changed = false;
    const bool writable = control.enabled && control.kind != ControlKind::Switch;
    kit::BeginDisabled(!writable, "why.material.read_only");
    switch (control.kind) {
    case ControlKind::Colour: changed = colour_edit(control, *s, next, false); break;
    case ControlKind::HdrColour: changed = colour_edit(control, *s, next, true); break;
    case ControlKind::Angle:
        changed = kit::SliderFloat(kit::label(control.label.c_str()), &next[0], control.min, control.max > control.min ? control.max : 360.f, "%.1f deg");
        break;
    case ControlKind::Switch: {
        bool on = s->value[0] != 0.f;
        kit::Checkbox(kit::label(control.label.c_str()), &on);
        ImGui::SameLine();
        kit::TextDisabled("locked");
        break;
    }
    case ControlKind::UvSet: {
        const int sets = std::clamp(static_cast<int>(control.max) + 1, 1, 4);
        int current = std::clamp(static_cast<int>(s->value[0]), 0, sets - 1);
        char preview[8];
        std::snprintf(preview, sizeof preview, "UV %d", current + 1);
        if (kit::BeginCombo(kit::label(control.label.c_str()), kit::opt_text(preview))) {
            for (int k = 0; k < sets; ++k) {
                char item[8];
                std::snprintf(item, sizeof item, "UV %d", k + 1);
                if (kit::Selectable(kit::label(item), k == current) && k != current) {
                    current = k;
                    next[0] = static_cast<f32>(k);
                    changed = true;
                }
            }
            ImGui::EndCombo();
        }
        break;
    }
    default: {
        const f32 hi = control.max > control.min ? std::max(control.max, control.soft_max ? s->value[0] : control.max) : control.min + 1.f;
        const ImGuiSliderFlags flags = (control.log_scale ? ImGuiSliderFlags_Logarithmic : ImGuiSliderFlags_None) |
                                       (control.soft_max ? ImGuiSliderFlags_None : ImGuiSliderFlags_AlwaysClamp);
        if (s->count <= 1) changed = kit::SliderFloat(kit::label(control.label.c_str()), &next[0], control.min, hi, kit::opt_text(row.format.data()), flags);
        else changed = kit::DragScalarN(kit::label(control.label.c_str()), ImGuiDataType_Float, next.data(), std::clamp<int>(s->count, 1, 4), 0.01f);
        break;
    }
    }
    kit::EndDisabled();
    tooltip(control);
    quest_chip(row, s);
    if (writable && ImGui::BeginPopupContextItem("reset")) {
        if (kit::MenuItem(kit::label("Reset to the look's own value"))) reset_socket(c, ui, *s);
        ImGui::EndPopup();
    }
    if (changed && writable) write_value(c, ui, *s, next);
    if (!control.enabled) muted(control.why);
    ImGui::PopID();
}

// ── Paint layers: layers over the whole material, baked into its maps on release (drags preview at 256 px).
constexpr std::array<const char*, ui::kMapTargets> kTargetNames{"Colour", "Glow", "Metal", "Roughness", "Opacity"};
const std::array<ui::UserText, 4> kChannelNames{"Red", "Green", "Blue", "Alpha"};
constexpr std::array<const char*, 6> kLayerKindNames{"Colour", "A map", "One channel of a map", "Noise", "Edge wear", "Gradient"};

bool value_target(ui::MapTarget t) { return t != ui::MapTarget::Colour && t != ui::MapTarget::Glow; }

struct LiveBaker {
    std::weak_ptr<ui::PaintLayerBaker> baker;
    const ui::EditorController*        owner{};
    u64                                map{};   // a bake that outlives its map must not land on the next one
};
// Every Layers list's baker, so the host tick finishes a bake with the window closed. Small: one per window.
std::vector<LiveBaker>& live_bakers() {
    static std::vector<LiveBaker> bakers;
    return bakers;
}

ui::PaintLayerBaker& baker_of(const ui::EditorController& c, PaintLayersUi& p) {
    if (p.baker == nullptr || p.baker_map != c.document_generation()) {
        p.baker = std::make_shared<ui::PaintLayerBaker>();
        p.baker_map = c.document_generation();
        live_bakers().push_back({p.baker, &c, p.baker_map});
    }
    return *p.baker;
}

// A game material's layers bake into its own row, which the install marks (ui::game_edit_mark); the window says so.
void bake_layers(ui::EditorController& c, MaterialEditorUi& ui) {
    PaintLayersUi&                                  p = ui.layers;
    const Result<std::optional<model::DerivedMark>> owed = ui::game_edit_mark(c, ui.model.material);
    if (!owed.has_value()) {
        ui.refusal = sentence_of(owed.diagnostics());
        return;
    }
    if (owed.value()) ui.notice = ui::game_edit_notice(c, *owed.value()).message;
    baker_of(c, p).commit(c, ui.model.material, p.stack);
}

// One widget's outcome: a drag frame previews; a release, or a click change, bakes once.
void layer_result(ui::EditorController& c, MaterialEditorUi& ui, bool changed) {
    PaintLayersUi& p = ui.layers;
    if (ImGui::IsItemDeactivatedAfterEdit() || (changed && !ImGui::IsItemActive())) {
        bake_layers(c, ui);
    } else if (changed) {
        baker_of(c, p).preview(c, ui.model.material, p.stack);
    }
}

// A colour on Colour and Glow, a 0..1 value (kept in rgb) on the others.
void layer_colour(ui::EditorController& c, MaterialEditorUi& ui, const char* label, bool value, std::array<f32, 4>& colour) {
    bool changed = false;
    if (value) {
        changed = kit::SliderFloat(kit::gated_label(label), &colour[0], 0.f, 1.f, "%.2f");
        colour[1] = colour[2] = colour[0];
    } else {
        changed = kit::ColorEdit3(kit::gated_label(label), colour.data(), ImGuiColorEditFlags_NoInputs);
    }
    layer_result(c, ui, changed);
}

const char* map_label(const PaintLayersUi& p, u64 texture) {
    for (const LayerMapChoice& m : p.maps)
        if (m.texture == texture) return m.label.c_str();
    return "Pick a map";
}

void layer_row(ui::EditorController& c, MaterialEditorUi& ui, std::size_t index, int& move, std::optional<std::size_t>& removed) {
    PaintLayersUi& p = ui.layers;
    ui::PaintLayer& l = p.stack[index];
    ImGui::PushID(static_cast<int>(index));
    kit::SubHeading(ui::shown_text(l.name.c_str()));
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9.f);
    if (kit::BeginCombo(kit::label("Paints"), kit::opt_text(kTargetNames[static_cast<std::size_t>(l.target)]))) {
        for (std::size_t t = 0; t < ui::kMapTargets; ++t) {
            kit::BeginDisabled(!p.has_target[t], "why.material.no_target");
            if (kit::Selectable(kit::label(kTargetNames[t]), t == static_cast<std::size_t>(l.target)) && t != static_cast<std::size_t>(l.target)) {
                l.target = static_cast<ui::MapTarget>(t);
                bake_layers(c, ui);
            }
            kit::EndDisabled();
            if (!p.has_target[t] && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                kit::SetTooltip(kit::format("This material's look has no %s map.", kTargetNames[t]));
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    int blend = static_cast<int>(l.blend);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7.f);
    if (kit::Combo(kit::label("Blend"), &blend, kBlendNames)) {
        l.blend = static_cast<ui::BlendMode>(blend);
        bake_layers(c, ui);
    }
    layer_result(c, ui, kit::SliderFloat(kit::label("Opacity"), &l.opacity, 0.f, 1.f, "%.2f"));

    const bool value = value_target(l.target);
    ui::Source& s = l.src;
    switch (s.kind) {
        case ui::LayerSourceKind::Colour: layer_colour(c, ui, value ? "Value" : "Colour", value, s.colour); break;
        case ui::LayerSourceKind::Texture:
        case ui::LayerSourceKind::TextureChannel: {
            if (kit::BeginCombo(kit::label("Map"), kit::opt_text(map_label(p, s.texture)))) {
                for (std::size_t i = 0; i < p.maps.size(); ++i) {
                    const LayerMapChoice& m = p.maps[i];
                    ImGui::PushID(static_cast<int>(i));   // two maps can share a name
                    const bool picked = kit::Selectable(kit::label(m.label.c_str()), m.texture == s.texture);
                    ImGui::PopID();
                    if (!picked || m.texture == s.texture) continue;
                    s.texture = m.texture;
                    bake_layers(c, ui);
                }
                ImGui::EndCombo();
            }
            if (s.kind == ui::LayerSourceKind::TextureChannel) {
                int channel = s.channel;
                if (kit::Combo(kit::label("Channel"), &channel, kChannelNames)) {
                    s.channel = static_cast<u8>(channel);
                    bake_layers(c, ui);
                }
            }
            break;
        }
        case ui::LayerSourceKind::Noise:
        case ui::LayerSourceKind::Gradient:
            layer_colour(c, ui, "From", value, s.colour);
            layer_colour(c, ui, "To", value, s.colour_b);
            if (s.kind == ui::LayerSourceKind::Noise) {
                layer_result(c, ui, kit::SliderFloat(kit::label("Size"), &s.scale, 1.f, 64.f, "%.0f across"));
                int seed = static_cast<int>(s.seed);
                if (kit::InputInt(kit::label("Seed"), &seed)) s.seed = static_cast<u32>(std::max(seed, 0));
                layer_result(c, ui, false);
            } else {
                layer_result(c, ui, kit::SliderFloat(kit::label("Angle"), &s.angle_deg, -180.f, 180.f, "%.0f deg"));
                if (kit::Checkbox(kit::label("Round"), &s.radial)) bake_layers(c, ui);
            }
            break;
        case ui::LayerSourceKind::EdgeWear:
            layer_colour(c, ui, value ? "Value" : "Colour", value, s.colour);
            layer_result(c, ui, kit::SliderFloat(kit::label("Wear"), &s.amount, 0.f, 1.f, "%.2f"));
            if (ImGui::IsItemHovered()) kit::SetTooltip("How much of the bump map's edges wear through.");
            layer_result(c, ui, kit::SliderFloat(kit::label("Break-up"), &s.scale, 1.f, 64.f, "%.0f"));
            break;
    }

    const char* mask = "None";
    for (const LayerMapChoice& m : p.maps)
        if (m.resource && m.resource == l.mask) mask = m.label.c_str();
    if (kit::BeginCombo(kit::label("Mask"), kit::opt_text(mask))) {
        if (kit::Selectable(kit::label("None"), !l.mask) && l.mask) {
            l.mask.reset();
            bake_layers(c, ui);
        }
        for (std::size_t i = 0; i < p.maps.size(); ++i) {
            const LayerMapChoice& m = p.maps[i];
            if (!m.resource) continue;
            ImGui::PushID(static_cast<int>(i));
            const bool picked = kit::Selectable(kit::label(m.label.c_str()), m.resource == l.mask);
            ImGui::PopID();
            if (!picked || m.resource == l.mask) continue;
            l.mask = m.resource;
            bake_layers(c, ui);
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) kit::SetTooltip("Where the layer shows: bright parts of the mask paint, dark parts keep what is under it.");

    kit::BeginDisabled(index == 0, "why.list.first");
    if (kit::Button("Up", kit::Kind::Secondary, kit::Size::Sm)) move = -1;
    kit::EndDisabled();
    ImGui::SameLine();
    kit::BeginDisabled(index + 1 == p.stack.size(), "why.list.last");
    if (kit::Button("Down", kit::Kind::Secondary, kit::Size::Sm)) move = 1;
    kit::EndDisabled();
    ImGui::SameLine();
    if (kit::Button("Remove", kit::Kind::Secondary, kit::Size::Sm)) removed = index;
    ImGui::PopID();
}

}  // namespace

ui::PaintLayer new_paint_layer(const PaintLayersUi& p, ui::LayerSourceKind kind) {
    ui::PaintLayer layer;
    layer.name = kLayerKindNames[static_cast<std::size_t>(kind)];
    layer.src.kind = kind;
    if (!p.maps.empty()) layer.src.texture = p.maps.front().texture;
    const auto first = std::ranges::find(p.has_target, true);
    if (first != p.has_target.end()) layer.target = static_cast<ui::MapTarget>(first - p.has_target.begin());
    return layer;
}

void draw_layer_thumbs(const MaterialEditorUi& ui) {
    const PaintLayersUi& p = ui.layers;
    if (p.baker == nullptr || p.baker->thumbs().empty() || !ui.model.graph) return;
    constexpr f32 kTexel = 2.f;
    for (const ui::LayerThumb& t : p.baker->thumbs()) {
        const char* label = "Map";
        for (const Socket& s : ui.model.graph->sockets)
            if (s.role == t.role && s.kind == ui::SocketKind::Texture) label = s.label.c_str();
        ImGui::BeginGroup();
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImDrawList* draw = ImGui::GetWindowDrawList();
        for (u32 y = 0; y < ui::kLayerThumbSide; ++y)
            for (u32 x = 0; x < ui::kLayerThumbSide; ++x) {
                const ImVec2 a{at.x + f32(x) * kTexel, at.y + f32(y) * kTexel};
                draw->AddRectFilled(a, {a.x + kTexel, a.y + kTexel}, t.rgba8[std::size_t(y) * ui::kLayerThumbSide + x]);
            }
        ImGui::Dummy({f32(ui::kLayerThumbSide) * kTexel, f32(ui::kLayerThumbSide) * kTexel});
        muted(label);
        ImGui::EndGroup();
        ImGui::SameLine();
    }
    ImGui::NewLine();
}

namespace {

void layers_section(ui::EditorController& c, MaterialEditorUi& ui) {
    PaintLayersUi& p = ui.layers;
    muted("Layers paint this material's maps and are baked into them, so the game (PC and Quest) shows plain textures.");
    int move = 0;
    std::optional<std::size_t> removed;
    std::size_t moved = 0;
    for (std::size_t i = 0; i < p.stack.size(); ++i) {
        int row_move = 0;
        layer_row(c, ui, i, row_move, removed);
        if (row_move != 0) move = row_move, moved = i;
    }
    if (removed) {
        p.stack.erase(p.stack.begin() + static_cast<std::ptrdiff_t>(*removed));
        bake_layers(c, ui);
    } else if (move != 0) {
        std::swap(p.stack[moved], p.stack[static_cast<std::size_t>(static_cast<std::ptrdiff_t>(moved) + move)]);
        bake_layers(c, ui);
    }

    const bool full = p.stack.size() >= ui::kMaxPaintLayers;
    kit::BeginDisabled(full, "why.material.layers_full");
    if (kit::Button("Add layer...", kit::Kind::Secondary, kit::Size::Sm)) ImGui::OpenPopup("add_paint_layer");
    kit::EndDisabled();
    if (full && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) kit::SetTooltip("A material takes at most 16 paint layers.");
    if (ImGui::BeginPopup("add_paint_layer")) {
        std::optional<ui::LayerSourceKind> kind;
        if (kit::MenuItem(kit::label("Colour"))) kind = ui::LayerSourceKind::Colour;
        if (kit::MenuItem(kit::label("Noise"))) kind = ui::LayerSourceKind::Noise;
        if (kit::MenuItem(kit::label("Gradient"))) kind = ui::LayerSourceKind::Gradient;
        if (kit::MenuItem(kit::label("Edge wear"))) kind = ui::LayerSourceKind::EdgeWear;
        if (kit::MenuItem(kit::label("A map"), nullptr, false, kit::EnabledIf{!p.maps.empty(), "why.menu.no_maps"})) kind = ui::LayerSourceKind::Texture;
        if (kit::MenuItem(kit::label("One channel of a map"), nullptr, false, kit::EnabledIf{!p.maps.empty(), "why.menu.no_maps"})) kind = ui::LayerSourceKind::TextureChannel;
        if (kind) {
            p.stack.push_back(new_paint_layer(p, *kind));
            bake_layers(c, ui);
        }
        ImGui::EndPopup();
    }
    if (p.baker != nullptr && p.baker->busy()) {
        ImGui::SameLine();
        muted("Baking layers...");
    }
    if (p.baker != nullptr && !p.baker->last_error().empty()) coloured(ImVec4(1.f, .45f, .35f, 1.f), p.baker->last_error());
    draw_layer_thumbs(ui);
}

// ── Paint: the open map's layer stack. Drags preview, releases and clicks commit (design 4.3.5).

}  // namespace

importers::RecipeSource new_recipe_source(importers::SourceKind kind, u64 stock_texture) {
    RecipeSource source;
    source.kind = kind;
    source.stock_texture = stock_texture;
    if (kind == SourceKind::LinearGradient || kind == SourceKind::RadialGradient) source.b = {0.f, 0.f, 0.f, 1.f};
    if (kind == SourceKind::Checker) source.scale = 8.f;
    return source;
}

namespace {

void open_paint(ui::EditorController& c, MaterialEditorUi& ui, std::size_t control) {
    EditorModel& m = ui.model;
    ui.paint = PaintUi{};
    if (!m.graph || control >= m.schema.controls.size()) return;
    const Socket* s = socket_of(m, m.schema.controls[control]);
    const std::optional<u64> input = s != nullptr ? map_input_of(*s) : std::nullopt;
    if (!input) return;
    PaintUi& p = ui.paint;
    p.control = control;
    p.loaded_revision = m.revision;
    p.edit.ref = codecs::MaterialRef{m.graph->summary.key, m.graph->summary.id};
    p.edit.scope = codecs::EditScope::Everywhere;
    p.edit.input = Symbol64{*input};
    Result<ui::RecipeSlotFormat> format = ui::recipe_slot_format(c, p.edit.ref, p.edit.input);
    if (!format.has_value()) {
        p.why = sentence_of(format.diagnostics());
        return;
    }
    p.format = std::move(format.value());
    if (std::optional<importers::TextureRecipe> recipe = ui::slot_recipe(c, p.edit.ref, p.edit.input)) {
        p.edit.recipe = std::move(*recipe);
        return;
    }
    // A plain map becomes a one-layer recipe of itself, so tint, generate and import all live in one model.
    p.edit.recipe = importers::TextureRecipe{};
    p.edit.recipe.target = p.format->target;
    if (p.format->bound_texture != 0) {
        RecipeLayer layer;
        layer.name = "Current map";
        layer.colour = new_recipe_source(SourceKind::StockMap, p.format->bound_texture);
        p.edit.recipe.layers.push_back(std::move(layer));
    }
}

// One widget's outcome: a drag frame previews; a release, or a click change, commits once.
void paint_result(const ui::EditorController& c, PaintUi& p, RecipeSink* sink, bool changed) {
    if (sink == nullptr) return;
    const bool active = ImGui::IsItemActive();
    if (ImGui::IsItemDeactivatedAfterEdit() || (changed && !active)) {
        if (!p.committed_this_frame) sink->commit(c, p.edit);
        p.committed_this_frame = true;
    } else if (changed) {
        sink->preview(c, p.edit);
    }
}

void commit_click(const ui::EditorController& c, PaintUi& p, RecipeSink* sink) {
    if (sink == nullptr || p.committed_this_frame) return;
    sink->commit(c, p.edit);
    p.committed_this_frame = true;
}

bool source_colour(const char* label, std::array<f32, 4>& value) {
    float rgb[3] = {value[0], value[1], value[2]};
    const bool changed = kit::ColorEdit3(kit::gated_label(label), rgb, ImGuiColorEditFlags_NoInputs);
    if (changed) value = {rgb[0], rgb[1], rgb[2], value[3]};
    return changed;
}

void source_rows(const ui::EditorController& c, PaintUi& p, RecipeSink* sink, RecipeSource& src) {
    switch (src.kind) {
    case SourceKind::Solid: paint_result(c, p, sink, source_colour("Colour", src.a)); break;
    case SourceKind::LinearGradient:
    case SourceKind::RadialGradient:
        paint_result(c, p, sink, source_colour("From", src.a));
        ImGui::SameLine();
        paint_result(c, p, sink, source_colour("To", src.b));
        if (src.kind == SourceKind::LinearGradient) paint_result(c, p, sink, kit::SliderFloat(kit::label("Angle"), &src.angle_deg, 0.f, 360.f, "%.0f deg"));
        break;
    case SourceKind::Noise:
        paint_result(c, p, sink, source_colour("Dark", src.b));
        ImGui::SameLine();
        paint_result(c, p, sink, source_colour("Light", src.a));
        paint_result(c, p, sink, kit::SliderFloat(kit::label("Feature size"), &src.scale, 0.5f, 64.f, "%.1f across", ImGuiSliderFlags_Logarithmic));
        paint_result(c, p, sink, kit::SliderFloat(kit::label("Roughness"), &src.roughness, 0.f, 1.f));
        {
            int seed = static_cast<int>(src.seed);
            const bool changed = kit::InputInt(kit::label("Seed"), &seed);
            if (changed) src.seed = static_cast<u32>(std::max(seed, 0));
            paint_result(c, p, sink, changed);
        }
        break;
    case SourceKind::Checker:
        paint_result(c, p, sink, source_colour("A", src.a));
        ImGui::SameLine();
        paint_result(c, p, sink, source_colour("B", src.b));
        paint_result(c, p, sink, kit::SliderFloat(kit::label("Cells per side"), &src.scale, 1.f, 64.f, "%.0f"));
        break;
    case SourceKind::Image:
    case SourceKind::StockMap: {
        int repeat[2] = {static_cast<int>(src.repeat_u), static_cast<int>(src.repeat_v)};
        const bool changed = kit::SliderInt2(kit::label("Repeat"), repeat, 1, 16);
        if (changed) {
            src.repeat_u = static_cast<u32>(std::max(repeat[0], 1));
            src.repeat_v = static_cast<u32>(std::max(repeat[1], 1));
        }
        paint_result(c, p, sink, changed);
        break;
    }
    }
    bool tinted = src.tint.has_value();
    if (kit::Checkbox(kit::label("Tint"), &tinted)) {
        if (tinted) src.tint = std::array<f32, 3>{1.f, 1.f, 1.f};
        else src.tint.reset();
        commit_click(c, p, sink);
    }
    if (src.tint) {
        ImGui::SameLine();
        float rgb[3] = {(*src.tint)[0], (*src.tint)[1], (*src.tint)[2]};
        const bool changed = kit::ColorEdit3(kit::label("##tint"), rgb, ImGuiColorEditFlags_NoInputs);
        if (changed) src.tint = std::array<f32, 3>{rgb[0], rgb[1], rgb[2]};
        paint_result(c, p, sink, changed);
    }
    ImGui::SameLine();
    if (kit::Button("Adjust...", kit::Kind::Secondary, kit::Size::Sm)) ImGui::OpenPopup("adjust");
    if (ImGui::BeginPopup("adjust")) {
        paint_result(c, p, sink, kit::SliderFloat(kit::label("Brightness"), &src.brightness, -1.f, 1.f));
        paint_result(c, p, sink, kit::SliderFloat(kit::label("Contrast"), &src.contrast, -1.f, 1.f));
        paint_result(c, p, sink, kit::SliderFloat(kit::label("Saturation"), &src.saturation, -1.f, 1.f));
        paint_result(c, p, sink, kit::SliderFloat(kit::label("Hue"), &src.hue_deg, -180.f, 180.f, "%.0f deg"));
        paint_result(c, p, sink, kit::SliderFloat(kit::label("Gamma"), &src.gamma, 0.2f, 5.f, "%.2f", ImGuiSliderFlags_Logarithmic));
        paint_result(c, p, sink, kit::Checkbox(kit::label("Invert"), &src.invert));
        ImGui::EndPopup();
    }
}

// The Add layer / Add mask menu. Image asks the host for a file; the rest are made here.
std::optional<RecipeSource> source_menu(MaterialEditorUi& ui) {
    const PaintUi& p = ui.paint;
    std::optional<RecipeSource> made;
    if (kit::MenuItem(kit::label("Image..."))) {
        ui.request = EditorRequest{EditorRequest::Kind::AddImageLayer, ui.model.material, p.edit.ref.stock, static_cast<u64>(p.edit.input)};
    }
    if (kit::MenuItem(kit::label("Solid colour"))) made = new_recipe_source(SourceKind::Solid, 0);
    if (kit::MenuItem(kit::label("Gradient"))) made = new_recipe_source(SourceKind::LinearGradient, 0);
    if (kit::MenuItem(kit::label("Radial gradient"))) made = new_recipe_source(SourceKind::RadialGradient, 0);
    if (kit::MenuItem(kit::label("Noise"))) made = new_recipe_source(SourceKind::Noise, 0);
    if (kit::MenuItem(kit::label("Checker"))) made = new_recipe_source(SourceKind::Checker, 0);
    const u64 current = p.format ? p.format->bound_texture : 0;
    if (kit::MenuItem(kit::label("The current map"), nullptr, false, kit::EnabledIf{current != 0, "why.menu.no_current_map"})) made = new_recipe_source(SourceKind::StockMap, current);
    return made;
}

const char* source_name(SourceKind kind) noexcept {
    switch (kind) {
    case SourceKind::Image: return "Image";
    case SourceKind::Solid: return "Solid colour";
    case SourceKind::LinearGradient: return "Gradient";
    case SourceKind::RadialGradient: return "Radial gradient";
    case SourceKind::Noise: return "Noise";
    case SourceKind::Checker: return "Checker";
    case SourceKind::StockMap: return "Game map";
    }
    return "Layer";
}

void layer_rows(ui::EditorController& c, MaterialEditorUi& ui, RecipeSink* sink) {
    PaintUi& p = ui.paint;
    std::vector<RecipeLayer>& layers = p.edit.recipe.layers;
    std::optional<std::size_t> remove, up, down;
    for (std::size_t i = 0; i < layers.size(); ++i) {
        RecipeLayer& layer = layers[i];
        ImGui::PushID(static_cast<int>(i));
        ImGui::Separator();
        if (kit::Checkbox(kit::label("##visible"), &layer.visible)) commit_click(c, p, sink);
        if (ImGui::IsItemHovered()) kit::SetTooltip("Show or hide this layer.");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9.f);
        input_string("##name", layer.name);
        if (ImGui::IsItemDeactivatedAfterEdit()) commit_click(c, p, sink);
        ImGui::SameLine();
        kit::TextDisabled(kit::format("%s", source_name(layer.colour.kind)));
        ImGui::SameLine();
        kit::BeginDisabled(i == 0, "why.list.last");
        if (kit::Button("Down", kit::Kind::Secondary, kit::Size::Sm)) down = i;
        kit::EndDisabled();
        ImGui::SameLine();
        kit::BeginDisabled(i + 1 == layers.size(), "why.list.first");
        if (kit::Button("Up", kit::Kind::Secondary, kit::Size::Sm)) up = i;
        kit::EndDisabled();
        ImGui::SameLine();
        if (kit::Button("Delete", kit::Kind::Secondary, kit::Size::Sm)) remove = i;
        const auto blend = static_cast<std::size_t>(layer.blend);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8.f);
        if (kit::BeginCombo(kit::label("Blend"), kit::opt_text(blend < kBlendNames.size() ? kBlendNames[blend].c_str() : "Normal"))) {
            for (std::size_t k = 0; k < kBlendNames.size(); ++k) {
                if (kit::Selectable(kit::label(kBlendNames[k].c_str()), k == blend) && k != blend) {
                    layer.blend = static_cast<BlendOp>(k);
                    commit_click(c, p, sink);
                }
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8.f);
        paint_result(c, p, sink, kit::SliderFloat(kit::label("Opacity"), &layer.opacity, 0.f, 1.f, "%.2f", ImGuiSliderFlags_AlwaysClamp));
        source_rows(c, p, sink, layer.colour);
        if (layer.mask) {
            ImGui::PushID("mask");
            kit::TextDisabled(kit::format("Mask: %s", source_name(layer.mask->kind)));
            ImGui::SameLine();
            if (kit::Button("Remove mask", kit::Kind::Secondary, kit::Size::Sm)) {
                layer.mask.reset();
                commit_click(c, p, sink);
            } else {
                source_rows(c, p, sink, *layer.mask);
            }
            ImGui::PopID();
        } else {
            if (kit::Button("Add mask...", kit::Kind::Secondary, kit::Size::Sm)) ImGui::OpenPopup("mask");
            if (ImGui::IsItemHovered()) kit::SetTooltip("Where this layer shows: white shows it, black hides it.");
            if (ImGui::BeginPopup("mask")) {
                if (std::optional<RecipeSource> mask = source_menu(ui); mask && mask->kind != SourceKind::StockMap) {
                    layer.mask = std::move(*mask);
                    commit_click(c, p, sink);
                }
                ImGui::EndPopup();
            }
        }
        ImGui::PopID();
    }
    if (remove) {
        layers.erase(layers.begin() + static_cast<std::ptrdiff_t>(*remove));
        commit_click(c, p, sink);
    } else if (up) {
        std::swap(layers[*up], layers[*up + 1]);
        commit_click(c, p, sink);
    } else if (down) {
        std::swap(layers[*down], layers[*down - 1]);
        commit_click(c, p, sink);
    }
}

void paint_panel(ui::EditorController& c, MaterialEditorUi& ui, RecipeSink* sink) {
    PaintUi& p = ui.paint;
    p.committed_this_frame = false;
    ImGui::Indent();
    ImGui::PushID("paint");
    if (!p.format) {
        muted(p.why);
        ImGui::PopID();
        ImGui::Unindent();
        return;
    }
    if (sink == nullptr) muted("Layers can be looked at but not changed here: no map maker is running.");
    switch (sink != nullptr ? sink->slot_state(p.edit.ref, p.edit.input) : ui::RecipeCommitQueue::Slot::Idle) {
    case ui::RecipeCommitQueue::Slot::Previewing: coloured(kInfo, "Previewing in the viewport..."); break;
    case ui::RecipeCommitQueue::Slot::Committing: coloured(kInfo, "Making full-size map..."); break;
    case ui::RecipeCommitQueue::Slot::Failed: coloured(kWarn, sink->last_error()); break;
    case ui::RecipeCommitQueue::Slot::Idle: break;
    }
    importers::TextureRecipe& recipe = p.edit.recipe;
    char size_text[16];
    if (recipe.width == 0) std::snprintf(size_text, sizeof size_text, "Auto");
    else std::snprintf(size_text, sizeof size_text, "%u px", recipe.width);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7.f);
    if (kit::BeginCombo(kit::label("Size"), kit::opt_text(size_text))) {
        for (const u32 side : kSizes) {
            char item[16];
            if (side == 0) std::snprintf(item, sizeof item, "Auto");
            else std::snprintf(item, sizeof item, "%u px", side);
            if (kit::Selectable(kit::label(item), side == recipe.width) && side != recipe.width) {
                recipe.width = side;
                recipe.height = side;
                commit_click(c, p, sink);
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) kit::SetTooltip("Auto: the largest image layer's size, else this map's own size.");
    ImGui::SameLine();
    kit::BeginDisabled(recipe.layers.size() >= importers::kRecipeMaxLayers, "why.material.layers_full");
    if (kit::Button("Add layer...", kit::Kind::Secondary, kit::Size::Sm)) ImGui::OpenPopup("add");
    kit::EndDisabled();
    if (ImGui::BeginPopup("add")) {
        if (std::optional<RecipeSource> source = source_menu(ui)) {
            RecipeLayer layer;
            layer.name = source_name(source->kind);
            layer.colour = std::move(*source);
            recipe.layers.push_back(std::move(layer));
            commit_click(c, p, sink);
        }
        ImGui::EndPopup();
    }
    if (recipe.target == importers::RecipeTarget::Normal) {
        muted("Layers here are heights: light is raised, dark is sunk.");
        paint_result(c, p, sink, kit::SliderFloat(kit::label("Bump strength"), &recipe.height_strength, 0.f, 8.f, "%.2f"));
    }
    if (recipe.target == importers::RecipeTarget::Surface) {
        muted("Pack channels: what the layers leave unset comes from these.");
        constexpr std::array<const char*, 4> kChannels{"Metal", "Roughness", "Tint mask", "Diffuse"};
        for (std::size_t k = 0; k < kChannels.size(); ++k) {
            paint_result(c, p, sink, kit::SliderFloat(kit::label(kChannels[k]), &recipe.surface.constant[k], 0.f, 1.f));
        }
    }
    if (recipe.layers.empty()) muted("No layers yet. Add layer... starts one.");
    layer_rows(c, ui, sink);
    ImGui::PopID();
    ImGui::Unindent();
}

// ── Tiling (design 4.3.4): linked values relative to the look's own, per-group overrides on the Shader channel.

void write_uv(ui::EditorController& c, MaterialEditorUi& ui, const ui::UvTransform& t) {
    begin_gesture(c, ui);
    remember(ui, ui::set_material_uv(c, ui.model.material, t));
    if (ui.refusal.empty()) ui.model.uv.linked = t;
}

// Mesh tiling rewrites every imported part's UVs, so a drag holds its value and writes once when let go.
void tiling_edit(ui::EditorController& c, MaterialEditorUi& ui, const ui::UvTransform& next, bool changed, bool released, bool held) {
    if (ui.model.uv_plan.channel != ui::UvChannel::Mesh || g_mutant_uv_write_each_frame) {
        ui.uv_pending.reset();   // the plan moved off the Mesh channel mid-drag
        if (changed) write_uv(c, ui, next);
        return;
    }
    if (changed) {
        ui.uv_pending          = next;
        ui.uv_pending_material = ui.model.material;
    }
    if (ui.uv_pending && (released || !held)) {
        const ui::UvTransform pending = *ui.uv_pending;
        ui.uv_pending.reset();
        write_uv(c, ui, pending);
    }
}

void tiling_section(ui::EditorController& c, MaterialEditorUi& ui) {
    EditorModel& m = ui.model;
    const ui::UvPlan& plan = m.uv_plan;
    if (g_trace != nullptr) g_trace->sections.push_back("Tiling");
    if (plan.channel == ui::UvChannel::None) {
        muted(plan.why.empty() ? "This look cannot tile." : plan.why);
        muted("Add a feature below with Tiling ticked to find a look that tiles.");
        return;
    }
    if (plan.channel == ui::UvChannel::Shader) {
        muted("Tiles in the shader (all objects).");
    } else {
        char line[160];
        std::snprintf(line, sizeof line, "Tiles by rewriting UVs of %zu imported objects; %u game props stay untiled.",
                      plan.mesh_parts.size(), plan.stock_users);
        muted(line);
    }
    if (ui.uv_pending && ui.uv_pending_material != m.material) ui.uv_pending.reset();
    ui::UvTransform next = ui.uv_pending ? *ui.uv_pending : m.uv.linked;
    bool changed = false;
    bool released = false;
    float tile[2] = {next.tile_u, next.tile_v};
    if (kit::DragFloat2(kit::label("Tile U / V"), tile, 0.01f, ui::kMinTile, ui::kMaxTile, "%.2fx", ImGuiSliderFlags_AlwaysClamp)) {
        next.tile_u = tile[0];
        next.tile_v = tile[1];
        changed = true;
    }
    released |= ImGui::IsItemDeactivatedAfterEdit();
    if (ImGui::IsItemHovered()) kit::SetTooltip("How many times the maps repeat across the surface. 2 = twice as small.");
    float offset[2] = {next.offset_u, next.offset_v};
    if (kit::DragFloat2(kit::label("Offset U / V"), offset, 0.005f, -1.f, 1.f, "%.3f")) {
        next.offset_u = offset[0];
        next.offset_v = offset[1];
        changed = true;
    }
    released |= ImGui::IsItemDeactivatedAfterEdit();
    if (ImGui::IsItemHovered()) kit::SetTooltip("Slides the maps along the surface.");
    if (plan.rotation) {
        changed |= kit::SliderFloat(kit::label("Rotation"), &next.rotation_deg, -180.f, 180.f, "%.0f deg");
        released |= ImGui::IsItemDeactivatedAfterEdit();
    }
    if (plan.scroll) {
        changed |= kit::DragFloat(kit::label("Scroll speed"), &next.scroll, 0.005f, -4.f, 4.f, "%.3f / s");
        released |= ImGui::IsItemDeactivatedAfterEdit();
        if (ImGui::IsItemHovered()) kit::SetTooltip("The maps move across the surface over time, in game too.");
    }
    // A typed value (Ctrl+click) holds the item active with no mouse down, so it too writes once, on Enter.
    tiling_edit(c, ui, next, changed, released, ImGui::IsAnyItemActive());
    if (ui.uv_pending) muted("The imported models take the new tiling when you let go.");
    for (std::size_t i = 0; i < m.uv.groups.size(); ++i) {
        ui::UvGroupValue& group = m.uv.groups[i];
        ImGui::PushID(static_cast<int>(i));
        const std::string title = group.label + (group.overridden ? " (set on its own)" : "") + "###group";
        if (kit::TreeNode(kit::label(title.c_str()))) {
            if (!group.previewed) muted("The editor's preview does not show this group; the game does.");
            ui::UvTransform value = group.value;
            float gt[2] = {value.tile_u, value.tile_v};
            float go[2] = {value.offset_u, value.offset_v};
            bool group_changed = false;
            if (kit::DragFloat2(kit::label("Tile"), gt, 0.01f, ui::kMinTile, ui::kMaxTile, "%.2fx", ImGuiSliderFlags_AlwaysClamp)) {
                value.tile_u = gt[0];
                value.tile_v = gt[1];
                group_changed = true;
            }
            if (kit::DragFloat2(kit::label("Offset"), go, 0.005f, -1.f, 1.f, "%.3f")) {
                value.offset_u = go[0];
                value.offset_v = go[1];
                group_changed = true;
            }
            if (group_changed) set_material_uv_group_value(c, ui, i, value);
            if (group.overridden && kit::Button("Follow the linked tiling again", kit::Kind::Secondary, kit::Size::Sm)) {
                reset_material_uv_group_value(c, ui, i);
            }
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
}

void blend_tiles(ui::EditorController& c, MaterialEditorUi& ui) {
    const ui::MaterialGraph& g = *ui.model.graph;
    const MaterialPass current = g.summary.pass;
    for (std::size_t i = 0; i < kPasses.size(); ++i) {
        const MaterialPass p = kPasses[i];
        const bool offered = p == current || std::ranges::find(g.passes, p) != g.passes.end();
        if (i > 0) ImGui::SameLine();
        kit::BeginDisabled(!offered, "why.material.pass_unavailable");
        if (p == current) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        const bool clicked = kit::Button(ui::shown_text(pass_name(p)));
        if (p == current) ImGui::PopStyleColor();
        kit::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) && !offered) kit::SetTooltip("No game material draws this look that way.");
        if (clicked && p != current) {
            const Status status = ui::rebase_material(c, ui.model.material, p, false);
            if (!status.ok() && has_code(status.diagnostics(), "MAT.REBASE.DROPS")) {
                ui.lossy_pass = p;
                ui.refusal = sentence_of(status.diagnostics());
            } else {
                ui.lossy_pass.reset();
                remember(ui, status);
            }
        }
    }
    if (ui.lossy_pass) {
        if (kit::Button("Change anyway")) {
            remember(ui, ui::rebase_material(c, ui.model.material, *ui.lossy_pass, true));
            ui.lossy_pass.reset();
        }
        ImGui::SameLine();
        if (kit::Button("Keep it")) {
            ui.lossy_pass.reset();
            ui.refusal.clear();
        }
    }
}

void quest_badge(const EditorModel& m) {
    const ui::QuestMaterialPlan& plan = m.quest;
    const char* text = "Quest: unknown";
    ImVec4 colour = kInfo;
    switch (plan.outcome) {
    case ui::QuestOutcome::Same: text = "Quest: same look"; colour = kGood; break;
    case ui::QuestOutcome::StandIn: text = "Quest: stand-in"; break;
    case ui::QuestOutcome::BasicStandIn: text = "Quest: basic stand-in"; colour = kWarn; break;
    case ui::QuestOutcome::NotAvailable: text = "Quest: not available"; colour = kWarn; break;
    case ui::QuestOutcome::Unknown: break;
    }
    kit::TextColored(colour, kit::text(text));
    if (ImGui::IsItemHovered()) {
        const std::string& why = plan.summary.empty() ? plan.why : plan.summary;
        if (!why.empty()) kit::SetTooltip(kit::text(why.c_str()));
    }
    if (!plan.stand_in_label.empty()) {
        ImGui::SameLine();
        kit::TextDisabled(kit::text(m.quest_stand_in.c_str()));
    }
    if (!plan.losses.empty()) {
        ImGui::SameLine();
        kit::TextDisabled(kit::text(m.quest_marked.c_str()));
    }
}

bool feature_offers(ui::EditorController& c, MaterialEditorUi& ui) {
    bool used = false;
    muted("Tick what this material should do; each offer is a game look that has it and keeps what you set.");
    for (std::size_t i = 0; i < kFeatures.size(); ++i) {
        if (i % 4 != 0) ImGui::SameLine();
        bool on = (ui.want & kFeatures[i].cap) != 0;
        if (kit::Checkbox(kit::label(kFeatures[i].label), &on)) {
            ui.want = on ? ui.want | kFeatures[i].cap : ui.want & ~kFeatures[i].cap;
            ui.offers.clear();
            ui.find_offers = ui.want != 0;
        }
    }
    if (ui.find_offers && ui::capability_index(c) != nullptr) {
        ui.offers = ui::suggest(c, ui.model.material, ui.want, 6);
        ui.find_offers = false;
    }
    if (ui.find_offers) muted("Looking through the game's materials...");
    else if (ui.want != 0 && ui.offers.empty()) muted("No game look has all of these and keeps this material's settings.");
    for (std::size_t i = 0; i < ui.offers.size(); ++i) {
        const ui::Suggestion& offer = ui.offers[i];
        ImGui::PushID(static_cast<int>(i));
        if (kit::Button("Use", kit::Kind::Secondary, kit::Size::Sm)) {
            remember(ui, ui::rebase_material_to(c, ui.model.material, offer.base, offer.pass));
            ui.offers.clear();
            ui.want = 0;
            used = ui.refusal.empty();
            ImGui::PopID();
            break;
        }
        ImGui::SameLine();
        kit::Text(kit::format("%s (%s)", offer.name.c_str(), pass_name(offer.pass)));
        if (!offer.dropped.empty() && ImGui::IsItemHovered()) {
            std::string dropped = "Loses: ";
            for (const ui::SuggestedSocket& d : offer.dropped) dropped += d.label + "  ";
            kit::SetTooltip(kit::format("%s", dropped.c_str()));
        }
        ImGui::PopID();
    }
    return used;
}

void features_row(ui::EditorController& c, MaterialEditorUi& ui) {
    if (!kit::TreeNode(kit::label("Add a feature..."))) return;
    feature_offers(c, ui);
    ImGui::TreePop();
}

void save_row(ui::EditorController& c, MaterialEditorUi& ui) {
    kit::SubHeading("Save and share");
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12.f);
    input_string("Library name", ui.save_name);
    ImGui::SameLine();
    kit::RadioButton("This project", &ui.save_scope, 0);
    ImGui::SameLine();
    kit::RadioButton("My library", &ui.save_scope, 1);
    if (ImGui::IsItemHovered()) kit::SetTooltip("My library is on this computer, for every project.");
    if (kit::Button("Save to library")) save_material_to_library(c, ui, false);
    if (ui.save_overwrite_offered) {
        ImGui::SameLine();
        if (kit::Button("Replace it")) save_material_to_library(c, ui, true);
    }
    ImGui::SameLine();
    if (kit::Button("Export file...")) ui.request = EditorRequest{EditorRequest::Kind::ExportFile, ui.model.material, ui.model.graph->summary.key, 0};
    if (ImGui::IsItemHovered()) kit::SetTooltip("An .ecmat file with this material's settings, layers and maps, for another project or person.");
}

void section_body(ui::EditorController& c, MaterialEditorUi& ui, RecipeSink* sink, const ui::Section& section) {
    if (!section.why.empty()) muted(section.why);
    for (const std::size_t index : section.controls) {
        if (index < ui.model.schema.controls.size()) control_row(c, ui, sink, index);
    }
    if (section.id == ui::SectionId::Tiling) tiling_section(c, ui);
}

bool needs_rebuild(const MaterialEditorUi& ui, ResourceId id, u64 revision) {
    if (g_mutant == EditorMutant::RebuildEachFrame) return true;
    if (id != ui.model.material) return true;
    // The game files finished reading after the badge read unknown: ask once more.
    if (!ui.gesture && ui.model.quest.outcome == ui::QuestOutcome::Unknown && ui.model.quest_world != quest_world_now()
        && !ui::g_mutant_quest_badge_stale)
        return true;
    if (revision == ui.model.revision) return false;
    return !ui.gesture || g_mutant == EditorMutant::RebuildInGesture;
}

void refresh_project_rows(const ui::EditorController& c, LibraryUi& l, u64 revision) {
    if (l.project_revision == revision || c.material_edit_open()) return;
    l.project_revision = revision;
    l.project = ui::project_materials(c);
}

void library_list(MaterialEditorUi& ui, std::span<const ui::MaterialSummary> rows) {
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(rows.size()));
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            const ui::MaterialSummary& m = rows[static_cast<std::size_t>(row)];
            ImGui::PushID(row);
            const char* label = m.label.empty() ? "(unnamed)" : m.label.c_str();
            if (kit::Selectable(kit::gated_label(label), ui.shown == m.id && m.id != ResourceId{})) ui.shown = m.id;
            if (ImGui::IsItemHovered()) kit::SetTooltip(kit::format("%s, used by %u", pass_name(m.pass), m.users));
            ImGui::PopID();
        }
    }
}

}  // namespace

void set_material_editor_trace(MaterialEditorTrace* t) { g_trace = t; }
void set_material_editor_schema_source(ui::MaterialSchema (*source)(const ui::MaterialGraph&)) { g_schema_source = source; }
void set_material_editor_quest_source(ui::QuestMaterialPlan (*source)(const ui::EditorController&, ResourceId)) { g_quest_source = source; }
void set_material_editor_quest_world_source(u32 (*source)()) { g_quest_world_source = source; }
void set_material_editor_mutant(EditorMutant mutant) noexcept { g_mutant = mutant; }
std::size_t material_editor_model_builds() noexcept { return g_model_builds; }

void poll_material_library(ui::EditorController& c, MaterialEditorUi& ui) {
    LibraryUi& l = ui.library;
    if (!l.index) l.index = std::make_unique<ui::MaterialLibraryIndex>();
    const double now = ImGui::GetTime();
    if (now >= l.next_scan) {
        l.index->request_scan(c);
        l.next_scan = now + 5.0;
    }
    l.index->poll();
    if (!l.import) return;
    const ui::EcmatImportJob::Step step = l.import->poll(c);
    if (step == ui::EcmatImportJob::Step::Preparing) return;
    if (step == ui::EcmatImportJob::Step::Done) {
        if (const std::optional<ResourceId> made = l.import->imported()) ui.shown = *made;
    } else {
        ui.refusal = l.import->error();
    }
    l.import.reset();
}

void use_saved_material(const ui::EditorController& c, MaterialEditorUi& ui, const ui::LibraryEntry& entry) {
    Result<std::vector<u8>>  bytes = fs_bytes::read_all_bytes(entry.file);
    Result<ui::EcmatPackage> package = bytes.has_value() ? ui::read_ecmat(bytes.value())
                                                         : Result<ui::EcmatPackage>(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
    if (package.has_value()) ui.library.import = std::make_unique<ui::EcmatImportJob>(c, std::move(package.value()), entry.name);
    else ui.refusal = sentence_of(package.diagnostics());
}

bool save_material_to_library(const ui::EditorController& c, MaterialEditorUi& ui, bool overwrite) {
    const ui::LibraryScope scope = ui.save_scope == 0 ? ui::LibraryScope::Project : ui::LibraryScope::User;
    const Result<std::filesystem::path> saved = ui::save_to_library(c, ui.model.material, scope, ui.save_name, overwrite, {});
    ui.save_overwrite_offered = !saved.has_value() && has_code(saved.diagnostics(), "MAT.LIB.EXISTS");
    ui.refusal = saved.has_value() ? std::string() : sentence_of(saved.diagnostics());
    if (saved.has_value()) ui.library.next_scan = 0.0;
    return saved.has_value();
}

void draw_game_materials(ui::EditorController& c, MaterialEditorUi& ui) {
    LibraryUi& l = ui.library;
    ImGui::SetNextItemWidth(-1.f);
    kit::InputTextWithHint(kit::label("##search"), "Search game materials", l.search.data(), l.search.size());
    const double now = ImGui::GetTime();
    if (l.shown_search != l.search.data() || (l.game.empty() && now >= l.next_game_read)) {   // empty: the game's files may still be read
        l.shown_search = l.search.data();
        l.game = ui::stock_material_catalog(c, l.shown_search, 400);
        l.next_game_read = now + 1.0;
    }
    if (l.game.empty()) muted("Nothing found. The game's materials show here once its files are read.");
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(l.game.size()));
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            const ui::MaterialSummary& m = l.game[static_cast<std::size_t>(row)];
            ImGui::PushID(row);
            if (kit::Button("Customize", kit::Kind::Secondary, kit::Size::Sm)) {
                Result<ResourceId> made = customize_stock_material(c, m.key, {}, codecs::EditScope::Everywhere,
                                                                   ui::free_material_name(c, ui::plain_stored_name(m.label, c.session().names())));
                if (made.has_value()) ui.shown = made.value();
                else ui.refusal = sentence_of(made.diagnostics());
            }
            if (ImGui::IsItemHovered()) kit::SetTooltip("Make a material of your own from this look, then edit it here.");
            ImGui::SameLine();
            kit::TextUnformatted(ui::shown_text(ui::plain_stored_name(m.label, c.session().names()).c_str()));
            if (ImGui::IsItemHovered()) kit::SetTooltip(kit::text(m.label.c_str()));
            ImGui::PopID();
        }
    }
}

void draw_saved_materials(ui::EditorController& c, MaterialEditorUi& ui) {
    LibraryUi& l = ui.library;
    const std::span<const ui::LibraryEntry> entries = l.index->entries();
    if (entries.empty()) muted("Nothing saved yet. Save to library keeps a material for this project or for every project.");
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const ui::LibraryEntry& e = entries[i];
        ImGui::PushID(static_cast<int>(i));
        kit::BeginDisabled(!e.fits || l.import != nullptr, "why.material.image_does_not_fit");
        if (kit::Button("Use", kit::Kind::Secondary, kit::Size::Sm)) use_saved_material(c, ui, e);
        kit::EndDisabled();
        if (!e.fits && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) kit::SetTooltip(kit::format("%s", e.why.c_str()));
        ImGui::SameLine();
        if (kit::Button("Delete", kit::Kind::Secondary, kit::Size::Sm)) ImGui::OpenPopup("delete");
        if (ImGui::BeginPopup("delete")) {
            kit::Text(kit::format("Delete %s from the library? Undo can't bring it back.", e.name.c_str()));
            kit::TextDisabled("Maps that already use it keep theirs.");
            if (kit::Button("Delete it", kit::Kind::Danger)) {
                const Status removed = ui::remove_from_library(c, e.file);
                if (!removed.ok()) ui.refusal = sentence_of(removed.diagnostics());
                l.next_scan = 0.0;
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (kit::Button("Keep it")) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        ImGui::SameLine();
        kit::Text(kit::format("%s  %s", e.name.c_str(), e.scope == ui::LibraryScope::Project ? "(project)" : "(mine)"));
        ImGui::PopID();
    }
}

void draw_material_editor_library(ui::EditorController& c, MaterialEditorUi& ui, u64 revision) {
    LibraryUi& l = ui.library;
    poll_material_library(c, ui);
    if (l.import) coloured(kInfo, "Importing a material...");
    if (kit::Button("+ New material")) ui.request = EditorRequest{EditorRequest::Kind::NewMaterial, {}, 0, 0};
    ImGui::SameLine();
    if (kit::Button("Import file...")) ui.request = EditorRequest{EditorRequest::Kind::ImportFile, {}, 0, 0};
    if (!ImGui::BeginTabBar("library")) return;
    if (kit::BeginTabItem(kit::label("Project"))) {
        refresh_project_rows(c, l, revision);
        if (l.project.empty()) muted("No materials of your own yet. + New material starts one.");
        library_list(ui, l.project);
        ImGui::EndTabItem();
    }
    if (kit::BeginTabItem(kit::label("Game"))) {
        draw_game_materials(c, ui);
        ImGui::EndTabItem();
    }
    if (kit::BeginTabItem(kit::label("Saved"))) {
        draw_saved_materials(c, ui);
        ImGui::EndTabItem();
    }
    ImGui::EndTabBar();
}

void sync_material_editor(ui::EditorController& c, MaterialEditorUi& ui, const RecipeSink* sink, u64 revision) {
    end_gesture_if_released(c, ui);
    if (ui.shown == ResourceId{}) return;
    if (needs_rebuild(ui, ui.shown, revision)) build_model(c, ui, ui.shown, revision);
    if (ui.paint.control != ui::kNoSocket && ui.paint.loaded_revision != ui.model.revision && sink != nullptr &&
        sink->slot_state(ui.paint.edit.ref, ui.paint.edit.input) == ui::RecipeCommitQueue::Slot::Idle && !ImGui::IsAnyItemActive()) {
        open_paint(c, ui, ui.paint.control);   // undo, redo or a landed commit: show the layers that made the map now
    }
}

void draw_material_editor_body(ui::EditorController& c, MaterialEditorUi& ui, RecipeSink* sink, u64 revision) {
    if (g_trace != nullptr) {
        g_trace->controls.clear();
        g_trace->quest_marks.clear();
        g_trace->sections.clear();
    }
    sync_material_editor(c, ui, sink, revision);
    if (ui.shown == ResourceId{}) {
        muted("Pick a material on the left, or + New material, to start.");
        return;
    }
    EditorModel& m = ui.model;
    ImGui::PushID(static_cast<int>(m.material));
    if (!m.graph) {
        muted(m.error);
        ImGui::PopID();
        return;
    }
    const ui::MaterialGraph& g = *m.graph;
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14.f);
    input_string("Name", ui.label);
    ui.label_active = ImGui::IsItemActive();
    if (ImGui::IsItemDeactivatedAfterEdit() && ui.label != g.summary.label) remember(ui, ui::rename_material(c, m.material, ui.label));
    ImGui::SameLine();
    quest_badge(m);
    kit::TextDisabled(kit::text(g.shader_line.c_str()));
    ImGui::SameLine();
    kit::TextDisabled(kit::text(g.summary.preview_exact ? "Preview: exact" : "Preview: approximate"));
    if (!g.preview_note.empty() && ImGui::IsItemHovered()) kit::SetTooltip(kit::format("%s", g.preview_note.c_str()));
    kit::BeginDisabled(g.summary.users == 0, "why.material.no_users");
    char users[48];
    std::snprintf(users, sizeof users, "Used by %u: select them", g.summary.users);
    if (kit::Button(ui::shown_text(users), kit::Kind::Secondary, kit::Size::Sm)) ui.request = EditorRequest{EditorRequest::Kind::SelectUsers, m.material, g.summary.key, 0};
    kit::EndDisabled();
    blend_tiles(c, ui);
    features_row(c, ui);
    if (!ui.refusal.empty()) coloured(kWarn, ui.refusal);
    if (!ui.notice.empty()) muted(ui.notice);

    for (const ui::Section& section : m.schema.sections) {
        ImGui::PushID(static_cast<int>(section.id));
        if (g_trace != nullptr && section.id != ui::SectionId::Tiling) g_trace->sections.push_back(section.label);
        const ImGuiTreeNodeFlags flags = section.in_use || section.id == ui::SectionId::Base ? ImGuiTreeNodeFlags_DefaultOpen : 0;
        if (kit::CollapsingHeader(ui::shown_text(section.label.c_str()), flags)) {
            kit::BeginDisabled(!section.drawable, "why.material.section_unavailable");
            section_body(c, ui, sink, section);
            kit::EndDisabled();
        } else {
            for (const std::size_t index : section.controls) {   // folded rows still count as listed
                if (index < m.schema.controls.size()) trace_control(m.schema.controls[index]);
            }
        }
        ImGui::PopID();
    }
    poll_material_layers(c, ui);
    if (!ui.layers_view && kit::CollapsingHeader("Paint layers", ui.layers.stack.empty() ? 0 : ImGuiTreeNodeFlags_DefaultOpen)) layers_section(c, ui);
    save_row(c, ui);
    ImGui::PopID();
}

void poll_material_layers(ui::EditorController& c, MaterialEditorUi& ui) {
    if (ui.layers.baker != nullptr) ui.layers.baker->poll(c);
    for (const auto& baker : ui.layers.landing) baker->poll(c);
    std::erase_if(ui.layers.landing, [](const auto& baker) { return !baker->commit_pending(); });
}

void end_released_edit(ui::EditorController& c, MaterialEditorUi& ui) { end_gesture_if_released(c, ui); }

void material_editor_layer_opacity(ui::EditorController& c, MaterialEditorUi& ui, std::size_t layer, f32 opacity, bool released) {
    PaintLayersUi& p = ui.layers;
    if (layer >= p.stack.size()) return;
    p.stack[layer].opacity = opacity;
    if (released) bake_layers(c, ui);
    else baker_of(c, p).preview(c, ui.model.material, p.stack);
}

void material_editor_drag_value(ui::EditorController& c, MaterialEditorUi& ui, std::size_t control, const std::array<f32, 4>& value) {
    if (control >= ui.model.schema.controls.size()) return;
    const Control& ctl = ui.model.schema.controls[control];
    Socket* s = socket_of(ui.model, ctl);
    if (s == nullptr || !ctl.enabled || ctl.kind == ControlKind::Switch) return;
    write_value(c, ui, *s, value);
}

void material_editor_drag_tiling(ui::EditorController& c, MaterialEditorUi& ui, const ui::UvTransform& value, bool released) {
    if (ui.uv_pending && ui.uv_pending_material != ui.model.material) ui.uv_pending.reset();
    tiling_edit(c, ui, value, !released, released, !released);
}

void material_editor_paint_opacity(ui::EditorController& c, MaterialEditorUi& ui, RecipeSink& sink, std::size_t layer, f32 opacity,
                                   bool released) {
    PaintUi& p = ui.paint;
    if (layer >= p.edit.recipe.layers.size()) return;
    p.edit.recipe.layers[layer].opacity = opacity;
    if (released) sink.commit(c, p.edit);
    else sink.preview(c, p.edit);
}

void apply_material_layers(ui::EditorController& c, MaterialEditorUi& ui) { bake_layers(c, ui); }
void preview_material_layers(ui::EditorController& c, MaterialEditorUi& ui) { baker_of(c, ui.layers).preview(c, ui.model.material, ui.layers.stack); }

void set_material_uv_group_value(ui::EditorController& c, MaterialEditorUi& ui, std::size_t index, const ui::UvTransform& value) {
    if (index >= ui.model.uv.groups.size()) return;
    ui::UvGroupValue& group = ui.model.uv.groups[index];
    begin_gesture(c, ui);
    remember(ui, ui::set_material_uv_group(c, ui.model.material, group.prefix, value));
    if (!ui.refusal.empty()) return;
    group.value = value;
    group.overridden = true;
}

void reset_material_uv_group_value(ui::EditorController& c, MaterialEditorUi& ui, std::size_t index) {
    if (index < ui.model.uv.groups.size()) remember(ui, ui::reset_material_uv_group(c, ui.model.material, ui.model.uv.groups[index].prefix));
}

void draw_material_quest_badge(const MaterialEditorUi& ui) { quest_badge(ui.model); }

void material_editor_open_paint(ui::EditorController& c, MaterialEditorUi& ui, std::size_t control) { open_paint(c, ui, control); }

void material_editor_add_image_layer(ui::EditorController& c, MaterialEditorUi& ui, RecipeSink& sink, const std::string& sha) {
    PaintUi& p = ui.paint;
    if (p.control == ui::kNoSocket || p.edit.recipe.layers.size() >= importers::kRecipeMaxLayers) return;
    RecipeLayer layer;
    layer.name = "Image";
    layer.colour.kind = SourceKind::Image;
    layer.colour.image = sha;
    p.edit.recipe.layers.push_back(std::move(layer));
    sink.commit(c, p.edit);
}

bool undo_with_recipes(ui::EditorController& c, RecipeSink* sink) {
    if (sink != nullptr && sink->cancel_pending()) return true;
    return c.undo();
}

Result<ResourceId> customize_stock_material(ui::EditorController& c, u64 stock, std::span<const ui::AssignTarget> targets,
                                            codecs::EditScope scope, std::string label) {
    ui::MaterialSource from;
    from.stock = stock;
    return customize_material(c, from, targets, scope, std::move(label));
}

Result<ResourceId> customize_material(ui::EditorController& c, const ui::MaterialSource& from, std::span<const ui::AssignTarget> targets,
                                      codecs::EditScope scope, std::string label) {
    ui::MaterialAction action(c, "Customize material");
    ui::CreateMaterial request;
    request.from = from;
    request.label = std::move(label);
    Result<ResourceId> made = ui::create_material(c, request);
    if (!made.has_value()) return made;
    if (!targets.empty()) {
        for (const ui::TargetFit& fit : ui::assignment_fit(c, targets, made.value())) {
            if (!fit.fits) return Result<ResourceId>(std::vector<Diagnostic>{Diagnostic{Severity::Blocking, fit.code, fit.why, {}, {}}});
        }
        const Status assigned = ui::assign_material(c, targets, made.value(), scope);
        if (!assigned.ok()) return Result<ResourceId>(std::vector<Diagnostic>(assigned.diagnostics().begin(), assigned.diagnostics().end()));
    }
    action.commit();
    return made;
}

namespace {

struct StaleTint {
    u64                                   stock{};
    ui::EditorController::TintTarget      now;    // base_sha: the game texture's current version
    model::TextureTint                    tint;   // as the edit holds it
    importers::DecodedChain               chain;
    std::shared_ptr<const model::TextureBody> body;
    std::string                           why;
};

struct StaleTintJob {
    const ui::EditorController*            owner{};
    std::optional<u64>                     scanned;   // document_generation of the last scan
    std::shared_ptr<std::vector<StaleTint>> items;
    std::future<void>                      work;
};

struct RetintCached {
    model::TextureTint                        tint;
    std::array<u8, 32>                        now{};
    std::shared_ptr<const model::TextureBody> body;
};

std::vector<StaleTintJob>& stale_tint_jobs() {
    static std::vector<StaleTintJob> jobs;
    return jobs;
}

StaleTintJob& stale_tint_job(const ui::EditorController& c) {
    std::vector<StaleTintJob>& jobs = stale_tint_jobs();
    for (StaleTintJob& job : jobs)
        if (job.owner == &c) return job;
    return jobs.emplace_back(StaleTintJob{&c, std::nullopt, nullptr, {}});
}

// Outlives the document: reopening a project, or opening it again after undoing a re-tint, encodes nothing twice.
std::vector<RetintCached>& retint_cache() {
    static std::vector<RetintCached> cache;
    return cache;
}

bool same_tint(const model::TextureTint& a, const model::TextureTint& b) {
    return a.input == b.input && a.base_texture == b.base_texture && a.base_sha == b.base_sha && a.tint == b.tint && a.mode == b.mode
        && std::memcmp(&a.hue, &b.hue, sizeof(model::HueShift)) == 0;
}

const model::MaterialEditBody* stock_edit_of(const model::Document& doc, u64 stock) {
    for (const model::Resource& r : doc.resources)
        if (const auto* edit = std::get_if<model::MaterialEditBody>(&r.body); edit != nullptr && static_cast<u64>(edit->base) == stock) return edit;
    return nullptr;
}

std::string tinted_texture_name(const ui::EditorController& c, const StaleTint& item) {
    if (const std::string_view name = c.session().names().lookup(item.now.base_texture); !name.empty()) return "'" + std::string(name) + "'";
    const std::string_view material = c.session().names().lookup(item.stock);
    return material.empty() ? std::string("a texture of a game material") : "the texture of material '" + std::string(material) + "'";
}

std::string listed(const std::vector<std::string>& names) {
    std::string out;
    for (std::size_t i = 0; i < names.size(); ++i) out += (i == 0 ? "" : i + 1 == names.size() ? " and " : ", ") + names[i];
    return out;
}

void install_retints(ui::EditorController& c, std::vector<StaleTint>& items) {
    std::vector<std::string> remade, failed;
    {
        ui::MaterialAction action(c, "Re-tint changed game textures");
        for (StaleTint& item : items) {
            const std::string name = tinted_texture_name(c, item);
            if (item.body == nullptr) {
                failed.push_back(name + " (" + item.why + ")");
                continue;
            }
            if (std::ranges::none_of(retint_cache(), [&](const RetintCached& e) { return same_tint(e.tint, item.tint) && e.now == item.now.base_sha; }))
                retint_cache().push_back({item.tint, item.now.base_sha, item.body});
            const model::MaterialEditBody* edit = stock_edit_of(c.document(), item.stock);
            const bool unchanged = edit != nullptr && std::ranges::any_of(edit->texture_tints, [&](const model::TextureTint& t) { return same_tint(t, item.tint); });
            if (!unchanged) continue;   // tinted again or reset since the scan: the user's newer choice stands
            const Status s = c.apply_texture_tint({item.stock, {}}, codecs::EditScope::Everywhere, item.now, item.tint.tint, item.tint.mode,
                                                  *item.body, item.tint.hue);
            if (s.ok()) remade.push_back(name);
            else failed.push_back(name + " (" + (s.diagnostics().empty() ? std::string("no reason given") : s.diagnostics().front().message) + ")");
        }
        if (!remade.empty()) action.commit();
    }
    if (!remade.empty()) {
        c.report_issue({Severity::Info, "TEX.TINT.REBASED",
                        "A game update changed " + listed(remade) + ", so your tint was made again from the new version, in the same colour. "
                        "Undo puts the old tint back.", std::nullopt, {}, {}});
    }
    if (!failed.empty()) {
        c.report_issue({Severity::Warning, "TEX.TINT.STALE_BASE",
                        "A game update changed " + listed(failed) + ", and the tint could not be made again. Tint it again in the Material "
                        "panel; until then the export refuses it.", std::nullopt, {}, {}});
    }
}

void scan_stale_tints(ui::EditorController& c, StaleTintJob& job) {
    auto items = std::make_shared<std::vector<StaleTint>>();
    for (const model::Resource& r : c.document().resources) {
        const auto* edit = std::get_if<model::MaterialEditBody>(&r.body);
        if (edit == nullptr) continue;
        const u64 stock = static_cast<u64>(edit->base);
        for (const model::TextureTint& tint : edit->texture_tints) {
            Result<ui::EditorController::TintTarget> now = c.texture_tint_target({stock, {}}, tint.input);
            if (!now.has_value() || now.value().base_texture != static_cast<u64>(tint.base_texture) || now.value().base_sha == tint.base_sha) continue;
            StaleTint item{stock, now.value(), tint, {}, nullptr, {}};
            for (const RetintCached& e : retint_cache())
                if (same_tint(e.tint, tint) && e.now == item.now.base_sha) item.body = e.body;
            if (item.body == nullptr) {
                Result<importers::DecodedChain> chain = c.decode_tint_base({stock, {}}, item.now);
                if (chain.has_value()) item.chain = std::move(chain.value());
                else item.why = chain.diagnostics().empty() ? "its new version cannot be read" : chain.diagnostics().front().message;
            }
            items->push_back(std::move(item));
        }
    }
    if (items->empty()) return;
    job.items = items;
    // The encode is the slow part (seconds for a large map); the decode above reads the game files, so it stays here.
    job.work = ui::app_async([items] {
        for (StaleTint& item : *items) {
            if (item.body != nullptr || !item.why.empty()) continue;
            Result<model::TextureBody> body =
                item.tint.mode == model::TintMode::HueShift
                    ? importers::hue_shift_texture(item.chain, item.chain.dxgi_format, item.tint.hue)
                    : importers::tint_texture(item.chain, item.chain.dxgi_format, item.tint.tint, item.tint.mode, item.tint.hue);
            if (body.has_value()) item.body = std::make_shared<const model::TextureBody>(std::move(body.value()));
            else item.why = body.diagnostics().empty() ? "the tint could not be encoded" : body.diagnostics().front().message;
            item.chain = {};
        }
    });
}

}  // namespace

bool stale_tints_pending(const ui::EditorController& c) {
    const StaleTintJob& job = stale_tint_job(c);
    return job.items != nullptr || !job.scanned || *job.scanned != c.document_generation();
}

void recheck_stale_tints(const ui::EditorController& c) { stale_tint_job(c).scanned.reset(); }

void tick_stale_tints(ui::EditorController& c) {
    StaleTintJob& job = stale_tint_job(c);
    if (job.items != nullptr) {
        if (job.work.valid() && job.work.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        if (job.scanned != c.document_generation()) {   // another document opened meanwhile: its own scan follows
            if (job.work.valid()) job.work.get();
            job.items.reset();
            return;
        }
        if (c.material_edit_open()) return;   // never inside the user's drag; the next frame installs
        if (job.work.valid()) job.work.get();
        const std::shared_ptr<std::vector<StaleTint>> items = std::move(job.items);
        install_retints(c, *items);
        return;
    }
    if (job.scanned == c.document_generation()) return;
    job.scanned = c.document_generation();
    if (g_mutant_stale_tint_skip || !c.session().is_open()) return;
    scan_stale_tints(c, job);
}

void tick_material_layer_bakes(ui::EditorController& c) {
    tick_stale_tints(c);
    std::vector<LiveBaker>& bakers = live_bakers();
    if (bakers.empty() || g_mutant == EditorMutant::TickNoop) return;
    std::erase_if(bakers, [&c](const LiveBaker& live) {
        const std::shared_ptr<ui::PaintLayerBaker> baker = live.baker.lock();
        if (baker == nullptr) return true;
        if (live.owner == &c && live.map == c.document_generation()) baker->poll(c);
        return false;
    });
}

void stop_material_layer_bakes() {
    for (const LiveBaker& live : live_bakers())
        if (const std::shared_ptr<ui::PaintLayerBaker> baker = live.baker.lock()) baker->stop();
}

}  // namespace echo::shell

// MATED P6: the Material Editor window (design 4.6). The columns are drawn by material_editor_view.cpp; this file
// docks them, runs what needs a file dialog or the selection, and owns the per-frame tick of the recipe queue.
#include "material_editor.hpp"
#include "material_editor_view.hpp"
#include "material_surface.hpp"
#include "page_work.hpp"
#include "panels.hpp"
#include "shell.hpp"
#include "add_popup.hpp"
#include "selftest_registry.hpp"
#include "ui_mode.hpp"

#include <echo/importers/model_import.hpp>
#include <ui/material_api.hpp>
#include <ui/material_ball.hpp>
#include <ui/shell_layout.hpp>

#include <echo/foundation/primitives.hpp>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <variant>

#include <imgui.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <commdlg.h>
#include "kit_imgui.hpp"
#undef ReplaceFile   // windows.h maps it to ReplaceFileW; SurfaceRequest::Kind has one

namespace echo::ui::detail {
extern bool g_mutant_both_sides_unrecorded;   // material_api.cpp
extern bool g_mutant_both_sides_blank_name;   // material_api.cpp
}

namespace echo::shell {
namespace {

namespace fs = std::filesystem;

struct EditorWindow {
    MaterialEditorUi           ui;
    NewMaterialUi              dialog;
    std::unique_ptr<QueueSink> sink;
    ui::RecipeCommitQueue*     sink_of{};
};

EditorWindow& editor_window() {
    static EditorWindow w;
    return w;
}

}  // namespace

namespace {
int                  g_window_frame = -2;   // the ImGui frame the Materials window last drew in
std::vector<ActorId> g_used_on;
bool                 g_even_light = false;

bool materials_window_drawn() { return g_window_frame >= ImGui::GetFrameCount() - 1; }
}  // namespace

bool materials_even_light() { return g_even_light; }
void set_materials_even_light(bool on) { g_even_light = on; }
bool selection_in_even_light() { return g_even_light && materials_window_drawn(); }

void use_materials_window() { g_window_frame = ImGui::GetFrameCount(); }

void use_selected_materials(Shell& s) {
    const auto selected = s.controller.selection().actors();
    g_used_on.assign(selected.begin(), selected.end());
}

bool materials_in_use(const Shell& s) {
    return materials_window_drawn()
        || (!g_used_on.empty() && std::ranges::equal(g_used_on, s.controller.selection().actors()));
}

MaterialEditorUi& material_editor_state() { return editor_window().ui; }

RecipeSink* recipe_sink(Shell& s) {
    EditorWindow& w = editor_window();
    if (!s.recipes) return nullptr;
    if (w.sink_of != s.recipes.get()) {
        w.sink = std::make_unique<QueueSink>(*s.recipes);
        w.sink_of = s.recipes.get();
    }
    return w.sink.get();
}

namespace {

fs::path pick_file(const wchar_t* filter, const wchar_t* extension, bool save) {
    wchar_t buffer[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = GetActiveWindow();
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = buffer;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrDefExt = extension;
    ofn.Flags = OFN_NOCHANGEDIR | (save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
    const BOOL chosen = save ? GetSaveFileNameW(&ofn) : GetOpenFileNameW(&ofn);
    return chosen ? fs::path(buffer) : fs::path{};
}

constexpr const wchar_t* kEcmatFilter = L"Echo material (*.ecmat)\0*.ecmat\0All files\0*.*\0";
constexpr const wchar_t* kImageFilter =
    L"Images (*.png, *.jpg, *.bmp, *.tif, *.tga, *.hdr, *.dds)\0*.png;*.jpg;*.jpeg;*.bmp;*.tif;*.tiff;*.gif;*.tga;*.hdr;*.dds\0All files\0*.*\0";

std::string sentence_of(std::span<const Diagnostic> diagnostics) {
    std::string out;
    for (const Diagnostic& d : diagnostics) out += (out.empty() ? "" : " ") + d.message;
    return out;
}

}  // namespace

fs::path pick_image_file() { return pick_file(kImageFilter, nullptr, false); }

void export_material_file(Shell& s, ResourceId material) {
    const fs::path file = pick_file(kEcmatFilter, L"ecmat", true);
    if (file.empty()) return;
    Result<ui::EcmatPackage> package = ui::package_material(s.controller, material, {});
    if (!package.has_value()) return log(s, LogLevel::Warning, sentence_of(package.diagnostics()));
    Result<std::vector<u8>> bytes = ui::write_ecmat(package.value());
    if (!bytes.has_value()) return log(s, LogLevel::Warning, sentence_of(bytes.diagnostics()));
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.value().data()), static_cast<std::streamsize>(bytes.value().size()));
    if (!out) return log(s, LogLevel::Warning, "Could not write " + path_utf8(file) + ".");
    log(s, LogLevel::Info, "Saved " + path_utf8(file) + ".");
}

void import_material_file(Shell& s) {
    MaterialEditorUi& ui = material_editor_state();
    if (ui.library.import) return log(s, LogLevel::Info, "Another material is still importing.");
    const fs::path file = pick_file(kEcmatFilter, L"ecmat", false);
    if (file.empty()) return;
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file);
    if (!bytes.has_value()) return log(s, LogLevel::Warning, sentence_of(bytes.diagnostics()));
    Result<ui::EcmatPackage> package = ui::read_ecmat(bytes.value());
    if (!package.has_value()) return log(s, LogLevel::Warning, sentence_of(package.diagnostics()));
    ui.library.import = std::make_unique<ui::EcmatImportJob>(s.controller, std::move(package.value()));
}

namespace {

void run_request(Shell& s, EditorWindow& w, const EditorRequest& r) {
    switch (r.kind) {
    case EditorRequest::Kind::ReplaceMap:
        run_surface_request(s, SurfaceRequest{SurfaceRequest::Kind::ReplaceFile, r.material, r.key, r.input});
        break;
    case EditorRequest::Kind::ReloadMap:
        run_surface_request(s, SurfaceRequest{SurfaceRequest::Kind::Reload, r.material, r.key, r.input});
        break;
    case EditorRequest::Kind::SaveMapPng:
        run_surface_request(s, SurfaceRequest{SurfaceRequest::Kind::SavePng, r.material, r.key, r.input});
        break;
    case EditorRequest::Kind::AddImageLayer: {
        RecipeSink* sink = recipe_sink(s);
        const fs::path file = sink != nullptr ? pick_image_file() : fs::path{};
        if (file.empty()) break;
        Result<std::string> sha = ui::add_recipe_source(s.controller, file);
        if (!sha.has_value()) log(s, LogLevel::Warning, sentence_of(sha.diagnostics()));
        else material_editor_add_image_layer(s.controller, w.ui, *sink, sha.value());
        break;
    }
    case EditorRequest::Kind::ExportFile: export_material_file(s, r.material); break;
    case EditorRequest::Kind::ImportFile: import_material_file(s); break;
    case EditorRequest::Kind::SelectUsers: {
        const std::vector<ActorId> users = material_user_actors(s.controller, r.key);
        s.controller.select(users, ui::SelectMode::Replace);
        break;
    }
    case EditorRequest::Kind::NewMaterial: open_new_material(w.dialog, {}, codecs::EditScope::Everywhere); break;
    case EditorRequest::Kind::ShowLayers: open_material_layers(s, r.material); break;
    }
}

void draw_look(Shell& s, EditorWindow& w) {
    if (w.ui.model.graph && w.ui.model.material == w.ui.shown) draw_surface_pictures(s, 0, w.ui.model.graph->summary);
    draw_material_editor_body(s.controller, w.ui, recipe_sink(s), s.content_revision);
}

void run_requests(Shell& s, EditorWindow& w) {
    if (w.ui.request) run_request(s, w, *std::exchange(w.ui.request, std::nullopt));
    poll_surface_jobs(s);
}

void draw_material_editor(Shell& s) {
    if (!s.session().is_open()) {
        kit::TextDisabled("Open a level to make and edit materials.");
        return;
    }
    EditorWindow& w = editor_window();
    w.ui.layers_view = false;
    ImGui::BeginChild("library", ImVec2(px(240.f), 0.f));
    draw_material_editor_library(s.controller, w.ui, s.content_revision);
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("look");
    draw_look(s, w);
    ImGui::EndChild();
    draw_new_material(s.controller, w.dialog, s.content_revision);
    if (w.dialog.created) w.ui.shown = *std::exchange(w.dialog.created, std::nullopt);
    run_requests(s, w);
}

const PanelRegistration kMaterialEditorPanel{{
    .id = "MaterialEditor",
    .title = "Material Editor",
    .icon = ICON_LC_PALETTE,
    .slot = DockSlot::Centre,
    .order = 20,
    .body = draw_material_editor,
    .starts_closed = true,
}};

}  // namespace

namespace {

// The save question was about this paint when another map opened: finished later, it would land on the new one.
void drop_other_maps_paint(Shell& s) {
    static u64 generation = 0;
    if (std::exchange(generation, s.session().generation()) == s.session().generation()) return;
    if (s.recipes) s.recipes->cancel_all();
    editor_window().ui.layers.baker.reset();
    editor_window().ui.layers.landing.clear();
}

bool paint_waits(Shell& s) {
    drop_other_maps_paint(s);
    const PaintLayersUi& layers = editor_window().ui.layers;
    return (s.recipes && s.recipes->commit_pending()) || !layers.landing.empty() || (layers.baker != nullptr && layers.baker->commit_pending());
}

const PageWorkRegistration kPaintWork{{.waiting = paint_waits}};

}  // namespace

void draw_material_settings(Shell& s) {
    EditorWindow& w = editor_window();
    w.ui.layers_view = true;
    draw_look(s, w);
    run_requests(s, w);
}

void tick_material_editor(Shell& s) {
    tick_page_work(s);
    if (s.session().is_open()) {
        tick_material_edits(s);
        end_released_edit(s.controller, editor_window().ui);
    }
    if (!s.recipes && (s.renderer || s.session().is_open())) s.recipes = std::make_unique<ui::RecipeCommitQueue>(s.renderer.get());
    if (!s.recipes) return;
    drop_other_maps_paint(s);
    if (!s.session().is_open()) {
        if (s.recipes->busy()) s.recipes->cancel_all();
        return;
    }
    s.recipes->poll(s.controller);
    poll_material_layers(s.controller, editor_window().ui);   // finished layers land with their page closed too
}

bool cancel_pending_recipe(Shell& s) { return s.recipes && s.recipes->cancel_pending(); }

// --selftest-fw-materials (FW 3.7, 6.3 "Both sides on/off, shape switch"): an imported box's material in the
// Material editor. A click on Both sides gives every face a back face and a second click takes them out again; clicks
// on the Shape and Light rows change what the moving picture asks for. --materials-mutant faces-left arms
// mat-faces-left (off forgets the back faces but keeps them).
namespace {

}  // namespace

}  // namespace echo::shell

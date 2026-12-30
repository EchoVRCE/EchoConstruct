// File > Import Model: pick a file, choose scale and up axis, look at the result from three sides and at the
// file's materials, name it, then place it in front of the camera through the controller (undoable). What each
// material became is said only after Place, from the placement's own notes (import_result.hpp).

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <future>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <windows.h>
#include <commdlg.h>

#include <lucide_icons.h>

#include <echo/codecs/collision_hull.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/importers/model_import.hpp>
#include <ui/app_jobs.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/feature_keys.hpp>
#include <ui/game_names.hpp>
#include <ui/id_name_snapshot.hpp>
#include <ui/pending_import.hpp>
#include <ui/picture_panel.hpp>
#include <ui/project_assets.hpp>
#include <ui/shell_layout.hpp>
#include "import_result.hpp"
#include "import_window.hpp"
#include "ui_mode.hpp"
#include "viewport_tools.hpp"
#include "material_editor.hpp"
#include "panels.hpp"
#include "ui_test_hooks.hpp"
#include "ui_kit.hpp"
#include "wait_time.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

namespace fs = std::filesystem;
using importers::ImportedModel;

struct ImportSettings {
    fs::path path;
    f32      scale{1.f};
    int      up{1};   // of an .obj, which doesn't say it: 0 = Z up, 1 = Y up, what Blender, Maya and Unity write by default
    bool     separate_objects{};
    bool     keep_lods{};
    ui::PicturePanel panel{.see_through = true};   // of a picture; its shape and alpha are read with the file

    bool operator==(const ImportSettings&) const = default;
};

struct Loaded {
    Result<ImportedModel>          result;
    double                         ms{};
    std::optional<ui::SourceStamp> stamp;   // the file as read, taken before the import reads it
    fs::path                       file;    // what the importer read: for a picture, the panel made of it
    std::optional<importers::PictureInfo> picture;
};

struct CollisionShapeChoice {
    codecs::CollisionShape shape;
    const char*            label;
    const char*            tooltip;
};

// The Inspector's "Collision mesh" names, so the two places read the same.
constexpr CollisionShapeChoice kCollisionShapes[] = {
    {codecs::CollisionShape::Exact, "Exact (every face)",
     "Every face of the model collides, exactly as drawn. The closest fit, and the most triangles."},
    {codecs::CollisionShape::ConvexHull, "Tight wrap",
     "One convex shell around the whole model, like shrink-wrap: very few triangles, but hollows, doorways and "
     "overhangs are filled in. A flat model keeps its faces."},
    {codecs::CollisionShape::Simplified, "Simplified",
     "The model's faces with nearby corners merged (about 5 cm apart on small props, up to 50 cm on big ones): "
     "keeps hollows and openings with far fewer triangles. Thin details can disappear."},
    {codecs::CollisionShape::Box, "Box", "One box around the whole model: the cheapest shape, for crates and blocks."},
    {codecs::CollisionShape::Sphere, "Sphere", "One sphere around the whole model, for balls and round props."},
    {codecs::CollisionShape::Capsule, "Capsule",
     "One capsule along the model's longest side, for posts, pipes and other long rounded props."},
};

struct ImportDialog {
    bool                         open_request{};
    bool                         place_when_loaded{};
    char                         path[1024]{};
    char                         name[128]{};
    bool                         movable{};
    bool                         keep_file_positions{};
    std::size_t                  collision_shape{};   // index into kCollisionShapes; kept for the session
    ImportSettings               settings;
    std::future<Loaded>          pending;
    double                       pending_since{};
    std::vector<std::future<Loaded>> abandoned;   // still running after the user moved on: dropping one would wait for it
    ImportSettings               pending_settings;
    u64                          pending_generation{};   // the level's, when the load started
    ui::PendingImport            import;
    bool                         placed{};
    std::optional<Aabb>          placed_drop_box;   // the last placement's main cluster, in the world
    ImportSettings               model_settings;
    fs::path                     model_file;
    std::optional<importers::PictureInfo> picture;   // set: the model is a picture's panel
    std::optional<ui::SourceStamp> model_stamp;
    double                       load_ms{};
    std::vector<std::string>     errors;
    std::vector<Vec3>            preview;           // triangle corners, decimated
    std::vector<ImU32>           preview_colours;   // per preview triangle: its slot's base colour
    std::vector<importers::ImportMaterialFileRow> material_rows;   // the loaded file's, taken on Load / Reload
    std::size_t                  bare_submeshes{};  // submeshes naming no material: they get the default
    std::optional<ImportResult>  result;            // the last placement's, until dismissed or the level closes
    u64                          result_generation{};
    std::vector<ActorId>         result_objects;    // what that placement selected
};

ImportDialog g_dialog;

constexpr std::size_t kPreviewTriangles = 30000;
constexpr std::size_t kMaterialRowsShown = 8;   // more scroll

int srgb_byte(f32 linear) {
    return static_cast<int>(std::lround(std::pow(std::clamp(linear, 0.f, 1.f), 1.f / 2.2f) * 255.f));
}

// Translucent, so the three views read overlapping faces.
ImU32 with_alpha(ImU32 colour, u8 alpha) {
    return (colour & ~IM_COL32_A_MASK) | (static_cast<ImU32>(alpha) << IM_COL32_A_SHIFT);
}

ImU32 preview_colour(const Vec4& linear) {
    const auto srgb = [](f32 v) { return static_cast<f32>(srgb_byte(v)) / 255.f; };
    return ImGui::ColorConvertFloat4ToU32(ImVec4(srgb(linear.x), srgb(linear.y), srgb(linear.z), 110.f / 255.f));
}

std::string sanitized_name(const fs::path& file) {
    std::string name = echo::path_utf8(file.stem());
    for (char& c : name) {
        if (c == '/' || c == '\\' || c == ' ') c = '_';
    }
    return name.empty() ? "model" : name;
}

fs::path utf8_path(const char* text) {
    return fs::path(std::u8string(reinterpret_cast<const char8_t*>(text)));
}

void copy_path(char (&out)[1024], const fs::path& path) {
    const std::u8string text = path.u8string();
    std::snprintf(out, sizeof out, "%s", reinterpret_cast<const char*>(text.c_str()));
}

// The Open dialog's file-type filter: one "Models" entry over every type import_model opens, then "All files".
std::wstring model_file_filter() {
    std::wstring shown, pattern;
    for (std::string_view ext : importers::model_file_extensions()) {
        const std::wstring star = L"*" + std::wstring(ext.begin(), ext.end());
        shown += (shown.empty() ? L"" : L", ") + star;
        pattern += (pattern.empty() ? L"" : L";") + star;
    }
    std::wstring filter = L"Models (" + shown + L")";
    filter.push_back(L'\0');
    filter += pattern;
    filter.push_back(L'\0');
    filter += L"All files";
    filter.push_back(L'\0');
    filter += L"*.*";
    filter.push_back(L'\0');
    return filter;
}

fs::path pick_model_file() {
    const std::wstring filter = model_file_filter();
    wchar_t       buffer[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = GetActiveWindow();
    ofn.lpstrFilter = filter.c_str();
    ofn.lpstrFile = buffer;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_NOCHANGEDIR | OFN_FILEMUSTEXIST;
    return GetOpenFileNameW(&ofn) ? fs::path(buffer) : fs::path{};
}

constexpr u32 kPictureSide = 72;   // of the small copy shown before a picture is added

fs::path picture_panels_dir() {
    const fs::path kept = user_settings_file("pictures");
    return kept.empty() ? cache_dir() / "pictures" : kept;
}

// Reads the picture and writes the panel the importer then reads in its place.
Result<fs::path> make_panel(const fs::path& picture, ui::PicturePanel panel, const fs::path& folder, std::optional<importers::PictureInfo>& info) {
    Result<importers::PictureInfo> read = importers::read_picture_info(picture, kPictureSide);
    if (!read.has_value()) return std::vector<Diagnostic>(read.diagnostics().begin(), read.diagnostics().end());
    info = std::move(read.value());
    panel.width_per_height = static_cast<f32>(info->width) / static_cast<f32>(info->height);
    panel.alpha = info->alpha;
    return ui::write_picture_panel(picture, panel, folder);
}

void clear_preview(ImportDialog& d) {
    d.picture.reset();
    d.preview.clear();
    d.preview_colours.clear();
    d.material_rows.clear();
    d.bare_submeshes = 0;
}

// Files of one kind and about one size take about as long.
std::string wait_key(const ImportDialog& d) {
    std::error_code ec;
    const auto      bytes = fs::file_size(d.pending_settings.path, ec);
    return "import " + echo::path_utf8(d.pending_settings.path.extension()) + " " + std::to_string(ec ? 0 : std::bit_width(bytes));
}

void start_load(Shell& s, ImportDialog& d) {
    d.import.discard();
    clear_preview(d);
    d.pending_generation = s.session().generation();
    d.settings.path = utf8_path(d.path);
    d.pending_settings = d.settings;
    d.errors.clear();
    // Said before anything starts: a file that opens through Blender, on a PC without it.
    if (std::string needs = importers::model_file_needs(d.settings.path); !needs.empty()) {
        d.errors.push_back(std::move(needs));
        return;
    }
    importers::ModelImportOptions options;
    options.file = d.settings.path;
    options.scale = d.settings.scale;
    options.up = d.settings.up == 0 ? importers::UpAxis::Z : importers::UpAxis::Y;
    options.defer_lightmap_uv = true;
    options.separate_objects = d.settings.separate_objects;
    options.keep_lods = d.settings.keep_lods;
    d.pending_since = ImGui::GetTime();
    d.pending = ui::app_async([options, panel = d.settings.panel, folder = picture_panels_dir(),
                               doc_names = ui::snapshot_id_names(s.session().document(), s.session().names()), game_names = ui::game_name_source(s.session().names_shared())]() mutable {
        const foundation::ScopedIdNamer namer(doc_names, game_names);
        const auto start = std::chrono::steady_clock::now();
        std::optional<importers::PictureInfo> picture;
        if (ui::is_picture_file(options.file)) {
            Result<fs::path> made = make_panel(options.file, panel, folder, picture);
            if (!made.has_value()) return Loaded{std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end()), 0, {}, options.file, {}};
            options.file = std::move(made.value());
        }
        std::optional<ui::SourceStamp> stamp = ui::stamp_source(options.file);
        Result<ImportedModel> result = importers::import_model(options);
        const std::chrono::duration<double, std::milli> ms = std::chrono::steady_clock::now() - start;
        return Loaded{std::move(result), ms.count(), stamp, options.file, std::move(picture)};
    });
}

void take_preview(ImportDialog& d) {
    clear_preview(d);
    const ImportedModel* model = d.import.model();
    if (!model) return;
    d.material_rows = importers::import_material_rows(*model);
    const ImU32 bare = preview_colour({importers::kDefaultImportAlbedo, importers::kDefaultImportAlbedo, importers::kDefaultImportAlbedo, 1.f});
    std::vector<ImU32> slot_colour;
    slot_colour.reserve(d.material_rows.size());
    for (const importers::ImportMaterialFileRow& row : d.material_rows) slot_colour.push_back(preview_colour(row.base_colour));
    const std::size_t stride = std::max<std::size_t>(1, model->triangles / kPreviewTriangles);
    std::size_t       triangle = 0;
    for (std::size_t p = 0; p < model->parts.size(); ++p) {
        const model::MeshBody& part = model->parts[p];
        for (std::size_t k = 0; k < part.submeshes.size(); ++k) {
            const model::MeshSubmesh& sub = part.submeshes[k];
            const int m = p < model->part_submesh_materials.size() && k < model->part_submesh_materials[p].size()
                              ? model->part_submesh_materials[p][k] : -1;
            const bool named = m >= 0 && static_cast<std::size_t>(m) < slot_colour.size();
            if (!named) ++d.bare_submeshes;
            const ImU32 colour = named ? slot_colour[static_cast<std::size_t>(m)] : bare;
            const std::size_t end = std::min<std::size_t>(std::size_t{sub.first_index} + sub.index_count, part.indices.size());
            for (std::size_t i = sub.first_index; i + 2 < end; i += 3, ++triangle) {
                if (triangle % stride != 0) continue;
                for (int c = 0; c < 3; ++c) d.preview.push_back(part.positions[part.indices[i + c]]);
                d.preview_colours.push_back(colour);
            }
        }
    }
}

void poll_load(Shell& s, ImportDialog& d) {
    if (!d.pending.valid() || d.pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    Loaded loaded = d.pending.get();
    if (loaded.result.has_value()) note_wait(wait_key(d), ImGui::GetTime() - d.pending_since);
    foundation::fill_names(loaded.result);
    d.load_ms = loaded.ms;
    if (loaded.result.has_value()) {
        d.import.hold(std::move(loaded.result.value()), d.pending_generation);
        d.placed = false;
        d.model_settings = d.pending_settings;
        d.model_stamp = loaded.stamp;
        d.model_file = std::move(loaded.file);
        take_preview(d);
        d.picture = std::move(loaded.picture);
        log(s, LogLevel::Info,
            "Loaded " + echo::path_utf8(d.model_settings.path.filename()) + ": " + std::to_string(d.import.model()->triangles)
                + " triangles in " + std::to_string(static_cast<int>(d.load_ms)) + " ms.");
    } else {
        d.import.discard();
        clear_preview(d);
        for (const Diagnostic& diag : loaded.result.diagnostics()) {
            if (diag.severity == Severity::Blocking) d.errors.push_back(diag.message);
        }
        for (const std::string& e : d.errors) log(s, LogLevel::Error, e);
    }
}

void follow_import(Shell& s, ImportDialog& d) {
    poll_load(s, d);
    if (d.import.follow(s.session()) && !d.placed) {
        clear_preview(d);
        log(s, LogLevel::Warning, std::string("Import of ") + d.name + " discarded: the level or project it was loaded under closed.");
    }
}

// One orthographic view: `h` and `v` pick the horizontal and vertical axes (sign = direction).
void draw_view(const char* label, const ImportDialog& d, int h, int v, ImVec2 size) {
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(origin, {origin.x + size.x, origin.y + size.y}, tok::bg_field);
    draw->AddRect(origin, {origin.x + size.x, origin.y + size.y}, tok::border_open);

    const auto axis = [](const Vec3& p, int a) {
        const f32 value = (a == 1 || a == -1) ? p.x : (a == 2 || a == -2) ? p.y : p.z;
        return a < 0 ? -value : value;
    };
    if (d.import.model() && !d.preview.empty()) {
        const Aabb& b = d.import.model()->bounds;
        const Vec3  corners[2] = {b.lo, b.hi};
        f32 h_lo = std::min(axis(corners[0], h), axis(corners[1], h));
        f32 h_hi = std::max(axis(corners[0], h), axis(corners[1], h));
        f32 v_lo = std::min(axis(corners[0], v), axis(corners[1], v));
        f32 v_hi = std::max(axis(corners[0], v), axis(corners[1], v));
        const f32 extent = std::max({h_hi - h_lo, v_hi - v_lo, 1e-4f});
        const f32 pixels = std::min(size.x, size.y) * 0.84f / extent;
        const ImVec2 centre{origin.x + size.x * 0.5f, origin.y + size.y * 0.5f};
        const f32 h_mid = (h_lo + h_hi) * 0.5f, v_mid = (v_lo + v_hi) * 0.5f;
        const auto to_screen = [&](const Vec3& p) {
            return ImVec2{centre.x + (axis(p, h) - h_mid) * pixels, centre.y - (axis(p, v) - v_mid) * pixels};
        };
        draw->PushClipRect(origin, {origin.x + size.x, origin.y + size.y}, true);
        for (std::size_t i = 0; i + 2 < d.preview.size(); i += 3) {
            draw->AddTriangleFilled(to_screen(d.preview[i]), to_screen(d.preview[i + 1]), to_screen(d.preview[i + 2]),
                                    d.preview_colours[i / 3]);
        }
        // The floor line (y = 0 in the model) shows where the model will stand.
        if (v == 2) {
            const f32 y = centre.y - (0.f - v_mid) * pixels;
            draw->AddLine({origin.x, y}, {origin.x + size.x, y}, with_alpha(tok::warn, 160));
        }
        draw->PopClipRect();
    }
    kit::AddText(draw, {origin.x + 6.f, origin.y + 4.f}, tok::text_dim, kit::text(label));
    ImGui::Dummy(size);
}

// True when the model is in the map.
bool place(Shell& s, ImportDialog& d) {
    const Vec3 at = point_in_view(s);
    if (!d.import.finish()) return false;
    const ImportedModel& model = *d.import.model();
    ui::Transform where;
    if (d.picture) {
        // The panel stands on the point, centred, and turns to the camera about its own middle.
        const Vec3 forward = s.viewport.camera.forward();
        const f32  half_turn = std::atan2(-forward.x, -forward.z) * 0.5f;
        where.rot = {0.f, std::sin(half_turn), 0.f, std::cos(half_turn)};
        where.pos = at;
    } else if (!d.keep_file_positions) {
        // The model's footprint centres on the point and its lowest point rests on it; the parts keep their layout.
        const Aabb& rest = model.drop_bounds;
        where.pos = {at.x - (rest.lo.x + rest.hi.x) * 0.5f, at.y - rest.lo.y, at.z - (rest.lo.z + rest.hi.z) * 0.5f};
    }
    std::vector<model::MeshBody> parts = model.parts;
    ui::EditorController::ImportedMaterials materials{model.textures, model.materials, model.part_submesh_materials};
    for (const std::string& note : model.placement_notes) log(s, LogLevel::Warning, note);
    for (const std::string& note : model.material_notes) log(s, LogLevel::Warning, note);
    for (const std::string& note : model.light_notes) log(s, LogLevel::Warning, note);
    std::optional<ui::ImportOrigin> origin;
    if (d.model_stamp) {
        origin = ui::ImportOrigin{d.model_file, d.model_settings.scale,
                                  d.model_settings.up == 0 ? importers::UpAxis::Z : importers::UpAxis::Y, *d.model_stamp,
                                  std::nullopt, d.settings.separate_objects, d.settings.keep_lods};
    } else {
        log(s, LogLevel::Warning, "The model's file could not be read back, so Library > Mine can't read it again.");
    }
    const bool        uses_default = import_uses_default_material(model);
    const std::size_t sources_before = s.controller.import_sources().size();
    const Status status = s.controller.place_imported_model(d.name, std::move(parts), model.part_bounds, where,
                                                            std::move(materials), std::move(origin), model.lights, d.movable,
                                                            kCollisionShapes[d.collision_shape].shape,
                                                            ui::EditorController::imported_layout(model));
    for (const Diagnostic& diag : status.diagnostics()) {
        log(s, diag.severity == Severity::Blocking ? LogLevel::Error : LogLevel::Warning, diag.message);
    }
    if (status.ok()) {
        log(s, LogLevel::Info, std::string("Placed ") + d.name + " (" + std::to_string(model.parts.size())
                                   + (model.parts.size() == 1 ? " mesh" : " meshes")
                                   + (model.lights.empty() ? std::string() : ", " + std::to_string(model.lights.size())
                                                                                 + (model.lights.size() == 1 ? " light" : " lights"))
                                   + ").");
        d.placed = true;
        std::vector<CreatedMaterial> made;
        const ui::ImportSources& sources = s.controller.import_sources();
        if (sources.size() > sources_before) {
            for (const auto& [key, file_name] : sources.back().materials) {
                const std::string_view label = s.session().names().lookup(key);
                made.push_back({key, label.empty() ? file_name : std::string(label)});
            }
        }
        d.result = summarize_import(d.name, model.materials, uses_default, status, made);
        d.result_generation = s.session().generation();
        const std::span<const ActorId> selected = s.controller.selection().actors();
        d.result_objects.assign(selected.begin(), selected.end());
        log(s, LogLevel::Info, d.result->line);
        d.placed_drop_box = Aabb{{model.drop_bounds.lo.x + where.pos.x, model.drop_bounds.lo.y + where.pos.y, model.drop_bounds.lo.z + where.pos.z},
                                 {model.drop_bounds.hi.x + where.pos.x, model.drop_bounds.hi.y + where.pos.y, model.drop_bounds.hi.z + where.pos.z}};
    } else {
        d.errors.clear();
        for (const Diagnostic& diag : status.diagnostics()) d.errors.push_back(diag.message);
    }
    return status.ok();
}

void draw_collision_choice(ImportDialog& d, const char* label) {
    if (!kit::BeginCombo(kit::label(label), kit::opt_text(kCollisionShapes[d.collision_shape].label))) return;
    for (std::size_t i = 0; i < std::size(kCollisionShapes); ++i) {
        if (kit::Selectable(kit::label(kCollisionShapes[i].label), i == d.collision_shape)) d.collision_shape = i;
        kit::SetItemTooltip([&] { return kit::format("%s", kCollisionShapes[i].tooltip); });
    }
    ImGui::EndCombo();
}

// The "In the file" table: what the file says, never what the placement will make of it.
void draw_file_materials(const ImportDialog& d, const ImportedModel& model) {
    kit::SubHeading("In the file");
    if (d.material_rows.empty()) {
        kit::TextDisabled("No face names a material: the model uses the default material.");
    } else {
        const f32         row_height = ImGui::GetFrameHeight();
        const std::size_t shown = std::min(d.material_rows.size(), kMaterialRowsShown);
        const ImVec2      size{0.f, row_height * static_cast<f32>(shown + 1) + ImGui::GetStyle().CellPadding.y * 2.f};
        constexpr ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY
                                        | ImGuiTableFlags_SizingStretchProp;
        if (ImGui::BeginTable("##in_file", 3, flags, size)) {
            ImGui::TableSetupScrollFreeze(0, 1);
            kit::TableSetupColumn(kit::label("Slot"));
            kit::TableSetupColumn(kit::label("Material in the file"));
            kit::TableSetupColumn(kit::label("Base colour"));
            ImGui::TableHeadersRow();
            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(d.material_rows.size()), row_height);
            while (clipper.Step()) {
                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                    const importers::ImportMaterialFileRow& row = d.material_rows[static_cast<std::size_t>(i)];
                    ImGui::TableNextRow(ImGuiTableRowFlags_None, row_height);
                    ImGui::TableNextColumn();
                    ImGui::AlignTextToFramePadding();
                    kit::TextUnformatted(kit::text(row.slot.c_str()));
                    ImGui::TableNextColumn();
                    if (row.file_material.empty()) {
                        kit::TextDisabled("(no name in the file)");
                    } else {
                        kit::TextUnformatted(kit::text(row.file_material.c_str()));
                    }
                    ImGui::TableNextColumn();
                    const ImVec2 at = ImGui::GetCursorScreenPos();
                    const f32    side = ImGui::GetTextLineHeight();
                    ImGui::GetWindowDrawList()->AddRectFilled({at.x, at.y + 2.f}, {at.x + side, at.y + 2.f + side},
                                                              preview_colour(row.base_colour) | IM_COL32_A_MASK);
                    ImGui::Dummy({side + 4.f, side});
                    ImGui::SameLine();
                    if (row.texture_missing) {
                        kit::TextColored(to_vec4(tok::warn), kit::format("%s (could not be read)",
                                           row.base_texture.empty() ? "texture" : row.base_texture.c_str()));
                    } else if (!row.base_texture.empty()) {
                        kit::TextUnformatted(kit::text(row.base_texture.c_str()));
                    } else {
                        kit::Text(kit::format("colour %d, %d, %d", srgb_byte(row.base_colour.x), srgb_byte(row.base_colour.y), srgb_byte(row.base_colour.z)));
                    }
                }
            }
            ImGui::EndTable();
        }
    }
    if (model.materials_ignored != 0) kit::TextDisabled(kit::format("%zu unused in the file", model.materials_ignored));
    if (!d.material_rows.empty() && d.bare_submeshes != 0) {
        kit::TextDisabled("Some faces name no material in the file: they use the default material.");
    }
}

// Selects what the placement made and shows its materials: the Material panel follows the selection, and the
// Material Editor opens on the one picked by name.
void pick_material(Shell& s, const ImportDialog& d, const ImportedMaterialResult& picked) {
    std::vector<ActorId> alive;
    for (ActorId id : d.result_objects) {
        if (model::find_actor(s.controller.document(), id)) alive.push_back(id);
    }
    if (!alive.empty()) s.controller.select(alive, ui::SelectMode::Replace);
    show_panel("Material");
    if (picked.key == 0) return;
    const auto& resources = s.controller.document().resources;
    const auto material = std::ranges::find_if(resources, [&](const model::Resource& r) {
        return r.kind == model::ResourceKind::Material && static_cast<u64>(r.name) == picked.key;
    });
    if (material != resources.end()) open_material_editor(s, material->id);
}

// ---- The Import window's page (import_window.cpp)

void draw_picture(const importers::PictureInfo& picture) {
    const f32 side = px(3);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    for (u32 y = 0; y < picture.small_height; ++y) {
        for (u32 x = 0; x < picture.small_width; ++x) {
            const ImVec2 corner{at.x + static_cast<f32>(x) * side, at.y + static_cast<f32>(y) * side};
            draw->AddRectFilled(corner, {corner.x + side, corner.y + side}, picture.small_rgba[std::size_t{y} * picture.small_width + x]);
        }
    }
    ImGui::Dummy({static_cast<f32>(picture.small_width) * side, static_cast<f32>(picture.small_height) * side});
}

void draw_picture_options(ImportDialog& d) {
    NumberEdit edit;
    if (number_field(kit::label("Height"), d.settings.scale, {.min = 0.05, .max = 500, .unit = "m"}, edit)) d.settings.scale = static_cast<f32>(edit.on(d.settings.scale));
    bool on = false;
    if (switch_field(kit::label("Glows by itself"), d.settings.panel.glows, on)) d.settings.panel.glows = on;
    item_tooltip("import_window.glows");
    if (d.picture && d.picture->alpha != importers::TextureAlpha::None
        && switch_field(kit::label("Keep the see-through parts"), d.settings.panel.see_through, on)) d.settings.panel.see_through = on;
}

void draw_model_options(ImportDialog& d) {
    // A Scale box, so "3 m" makes the model 3 m high.
    const Aabb* box = d.import.model() ? &d.import.model()->bounds : nullptr;
    const f32   metres = box && d.model_settings.scale > 0.f ? (box->hi.y - box->lo.y) / d.model_settings.scale : 0.f;
    NumberEdit  edit;
    if (number_field(kit::label("Size"), d.settings.scale, {.min = 0.0001, .max = 10000, .unit = "x", .metres_per_unit = metres}, edit))
        d.settings.scale = static_cast<f32>(edit.on(d.settings.scale));
    item_tooltip("import_window.size");
    if (!importers::format_declares_up_axis(d.settings.path)) {
        static const ui::UserText kUp[] = {"Z, if it lies on its side", "Y, as most programs save it"};
        int up = d.settings.up;
        if (choice_field(kit::label("Up in the file"), kUp, d.settings.up, up)) d.settings.up = up;
        item_tooltip("import_window.up");
    }
    draw_collision_choice(d, "Solid shape");
    if (!kit::TreeNodeEx(kit::label("More options"))) return;
    bool on = false;
    if (switch_field(kit::label("Every object on its own"), d.settings.separate_objects, on)) d.settings.separate_objects = on;
    item_tooltip("import_window.separate");
    if (switch_field(kit::label("Keep its lighter versions"), d.settings.keep_lods, on)) d.settings.keep_lods = on;
    item_tooltip("import_window.lods");
    if (switch_field(kit::label("Place it where the file says"), d.keep_file_positions, on)) d.keep_file_positions = on;
    item_tooltip("import_window.positions");
    ImGui::TreePop();
}

void draw_model_result(const ImportDialog& d, const ImportedModel& model) {
    const Aabb& b = model.bounds;
    if (d.picture) {
        kit::Text(kit::format("%.2f x %.2f m, from a picture of %u x %u", b.hi.x - b.lo.x, b.hi.y - b.lo.y, d.picture->width, d.picture->height));
        return;
    }
    const f32    gap = ImGui::GetStyle().ItemSpacing.x;
    const f32    width = (ImGui::GetContentRegionAvail().x - gap * 2) / 3;
    const ImVec2 view{width, width * 0.8f};
    draw_view("Front", d, 1, 2, view);
    ImGui::SameLine();
    draw_view("Side", d, -3, 2, view);
    ImGui::SameLine();
    draw_view("Top", d, 1, -3, view);
    kit::Text(kit::format("%.2f x %.2f x %.2f m, %zu triangles", b.hi.x - b.lo.x, b.hi.y - b.lo.y, b.hi.z - b.lo.z, model.triangles));
    if (kit::TreeNodeEx(kit::label("Its materials"))) {
        draw_file_materials(d, model);
        ImGui::TreePop();
    }
}

// Several materials: the user picks one. `d.result` names them.
void see_import_materials(Shell& s) {
    if (!g_dialog.result) return;
    const std::vector<ImportedMaterialResult>& made = g_dialog.result->materials;
    if (made.size() == 1) return pick_material(s, g_dialog, made.front());
    ChooseSpec list;
    list.title = "Which material?";
    for (std::size_t i = 0; i < made.size(); ++i) list.rows.push_back({i, made[i].label, {}, ICON_LC_PALETTE});
    list.on_pick = [made](Shell& shell, u64 key) { pick_material(shell, g_dialog, made[static_cast<std::size_t>(key)]); };
    choose(s, std::move(list));
}

}  // namespace

Vec3 point_in_view(const Shell& s) {
    const render::FlyCamera& camera = s.viewport.camera;
    const Vec3 forward = camera.forward();
    const auto along = [&](f32 t) { return Vec3{camera.eye.x + forward.x * t, camera.eye.y + forward.y * t, camera.eye.z + forward.z * t}; };
    if (s.renderer) {
        if (const std::optional<render::PickHit> hit = s.renderer->pick({camera.eye, forward})) return hit->point;
        if (const f32 floor = forward.y < -1e-3f ? -camera.eye.y / forward.y : 500.f; floor < 500.f) return along(floor);
    }
    return along(10.f);
}

bool begin_model_import(Shell& s, const fs::path& file) {
    const bool picture = ui::is_picture_file(file);
    if (!picture && !importers::is_model_file(file)) return false;
    ImportDialog& d = g_dialog;
    d.settings = {};
    if (picture) d.settings.scale = 2.f;
    d.keep_file_positions = false;
    d.place_when_loaded = false;
    copy_path(d.path, file);
    std::snprintf(d.name, sizeof d.name, "%s", sanitized_name(file).c_str());
    start_load(s, d);
    return true;
}

void draw_model_import(Shell& s) {
    ImportDialog&     d = g_dialog;
    const std::string file = echo::path_utf8(d.settings.path.filename());
    kit::TextDisabled(kit::format("%s", file.c_str()));
    std::string name = d.name;
    if (text_field(kit::label("Name"), name)) std::snprintf(d.name, sizeof d.name, "%s", sanitized_name(echo::path_from_utf8(name + ".x")).c_str());
    const bool picture = ui::is_picture_file(d.settings.path);
    if (picture) draw_picture_options(d);
    else draw_model_options(d);
    ImGui::Spacing();
    if (d.picture) draw_picture(*d.picture);
    if (const ImportedModel* model = d.import.model()) draw_model_result(d, *model);
    for (const std::string& e : d.errors) {
        ImGui::PushTextWrapPos(0.f);
        kit::TextColored(to_vec4(tok::error), kit::format("%s", e.c_str()));
        ImGui::PopTextWrapPos();
    }
    // A changed option reads the file again by itself.
    const bool changed = !(d.settings == d.pending_settings);
    const bool dropped = d.import.model() == nullptr && d.errors.empty() && s.session().is_open();   // another map was opened
    if (!d.pending.valid() && (changed || dropped)) start_load(s, d);
}

std::string model_import_waits(Shell& s) {
    const ImportDialog& d = g_dialog;
    if (!s.session().is_open()) return "Open or make a map first.";
    if (d.pending.valid() || !(d.settings == d.pending_settings)) {
        const fs::path type = d.settings.path.extension();
        return type == ".blend" || type == ".fbx" ? "Blender is opening the file." : "Still reading the file.";
    }
    if (d.import.model() == nullptr) return d.errors.empty() ? "Still reading the file." : "This file can't be added. The line in red says why.";
    if (d.import.state() == ui::PendingImport::State::Unwrapping) return "Still getting it ready for lighting. This can take a moment.";
    return {};
}

bool add_model_import(Shell& s) {
    ImportDialog& d = g_dialog;
    if (!place(s, d)) return false;
    const bool pick = d.result && d.result->offer_pick_materials && !d.picture;
    message(s, std::string(d.name) + " is in your map.", pick ? "See its materials" : "", pick ? see_import_materials : nullptr);
    return true;
}

void drop_model_import() {
    ImportDialog& d = g_dialog;
    if (d.pending.valid()) d.abandoned.push_back(std::move(d.pending));
    d.import.discard();
    d.errors.clear();
    clear_preview(d);
}

void tick_model_import(Shell& s) {
    ImportDialog& d = g_dialog;
    std::erase_if(d.abandoned, [](std::future<Loaded>& load) { return load.wait_for(std::chrono::seconds(0)) == std::future_status::ready; });
    follow_import(s, d);
    if (d.place_when_loaded && !d.pending.valid() && model_import_waits(s).empty()) {
        d.place_when_loaded = false;
        (void)place(s, d);
    }
}

void open_import_dialog(Shell& s, const fs::path& file, bool place_when_loaded) {
    if (new_layout() && !place_when_loaded) return open_import(s, file.empty() ? std::span<const fs::path>() : std::span(&file, 1));
    ImportDialog& d = g_dialog;
    d.open_request = true;
    d.place_when_loaded = place_when_loaded;
    if (!file.empty()) {
        copy_path(d.path, file);
        std::snprintf(d.name, sizeof d.name, "%s", sanitized_name(file).c_str());
        start_load(s, d);
    }
}

void draw_import_dialog(Shell& s) {
    ImportDialog& d = g_dialog;
    if (d.open_request) {
        ImGui::OpenPopup("Import Model");
        d.open_request = false;
    }
    follow_import(s, d);
    ImGui::SetNextWindowSize({760.f, 0.f}, ImGuiCond_Appearing);
    ECHO_TEST_OPEN("Import Model");
    if (!kit::BeginPopupModal(kit::label("Import Model"), nullptr, ImGuiWindowFlags_NoSavedSettings)) return;

    const bool loading = d.pending.valid();
    ImGui::SetNextItemWidth(-110.f);
    kit::InputText(kit::label("##file"), d.path, sizeof d.path);
    ImGui::SameLine();
    if (kit::Button(ICON_LC_FOLDER_OPEN "  Browse...") && !loading) {
        const fs::path picked = pick_model_file();
        if (!picked.empty()) {
            copy_path(d.path, picked);
            std::snprintf(d.name, sizeof d.name, "%s", sanitized_name(picked).c_str());
            start_load(s, d);
        }
    }

    const fs::path current = utf8_path(d.path);
    const bool declares_up = importers::format_declares_up_axis(current);
    ImGui::SetNextItemWidth(120.f);
    kit::InputFloat(kit::label("Scale"), &d.settings.scale, 0.f, 0.f, "%.4g");
    kit::SetItemTooltip("Source units to metres. 1 = the file is already in metres (Blender's default).");
    ImGui::SameLine(0.f, 24.f);
    kit::BeginDisabled(declares_up, "why.import.file_sets_up");
    ImGui::SetNextItemWidth(150.f);
    static const ui::UserText kAxes[] = {"Z up", "Y up"};
    kit::Combo(kit::label("Up axis"), &d.settings.up, kAxes);
    kit::EndDisabled();
    if (declares_up) {
        ImGui::SameLine();
        kit::TextDisabled("(set by the file)");
    }
    ImGui::SetNextItemWidth(260.f);
    kit::InputText(kit::label("Name"), d.name, sizeof d.name);
    kit::Checkbox(kit::label("Keep file positions"), &d.keep_file_positions);
    kit::SetItemTooltip("Place the objects at the coordinates they have in the file, for a scene built in level "
                          "coordinates. Off: the model drops onto the surface at the centre of the view.");
    kit::Checkbox(kit::label("Separate objects"), &d.settings.separate_objects);
    kit::SetItemTooltip("Keep each object in the file as its own part instead of merging neighbouring objects, so "
                          "each can be selected and moved on its own. One undo step places them all.");
    kit::Checkbox(kit::label("Keep levels of detail"), &d.settings.keep_lods);
    kit::SetItemTooltip("Keep the file's _LOD1, _LOD2 and further objects as far levels of detail of their _LOD0 "
                          "object. They switch at the distances the game's own models use for their size.");
    if (const std::string_view note = ui::evidence::feature_note(ui::feature_keys::kModelsLods); !note.empty()) {
        ImGui::SameLine();
        kit::TextDisabled(kit::format("%s", note.data()));
    }
    ImGui::SetNextItemWidth(180.f);
    draw_collision_choice(d, "Collision");
    kit::SetItemTooltip("How the placed objects collide. Change it later per object in Details, under Collision "
                          "section (\"Collision mesh\").");

    ImportSettings wanted = d.settings;
    wanted.path = current;
    const ImportedModel* model = d.import.model();
    const bool stale = model && !(wanted == d.model_settings);
    kit::BeginDisabled(loading || d.path[0] == '\0', "why.import.no_file");
    if (kit::Button(ui::shown_text(loading ? "Loading..." : (stale ? ICON_LC_REFRESH_CW "  Reload" : ICON_LC_EYE "  Load preview")))) {
        start_load(s, d);
    }
    kit::EndDisabled();
    if (loading) {
        const bool through_blender = current.extension() == ".blend" || current.extension() == ".fbx";
        draw_wait(through_blender ? ui::UserText("Blender is opening the file.") : ui::UserText("Reading the file."),
                  {.key = wait_key(d), .seconds = ImGui::GetTime() - d.pending_since});
    }

    ImGui::Separator();
    const ImVec2 view{236.f, 200.f};
    draw_view("Front  (X right, Y up)", d, 1, 2, view);
    ImGui::SameLine();
    draw_view("Side  (-Z right, Y up)", d, -3, 2, view);
    ImGui::SameLine();
    draw_view("Top  (X right, -Z up)", d, 1, -3, view);

    if (model) {
        const Aabb& b = model->bounds;
        kit::Text(kit::format("%s  |  %zu triangles, %zu vertices, %zu mesh%s  |  %.2f x %.2f x %.2f m  |  %.0f ms",
                    model->format.c_str(), model->triangles, model->vertices, model->parts.size(),
                    model->parts.size() == 1 ? "" : "es", b.hi.x - b.lo.x, b.hi.y - b.lo.y, b.hi.z - b.lo.z,
                    d.load_ms));
        kit::TextDisabled(kit::format("Orientation: %s.", model->basis.c_str()));
        if (stale) kit::TextColored(to_vec4(tok::warn), "Settings changed: press Reload to update the preview.");
        draw_file_materials(d, *model);
    }
    for (const std::string& e : d.errors) {
        ImGui::PushTextWrapPos(0.f);
        kit::TextColored(to_vec4(tok::error), kit::format("%s", e.c_str()));
        ImGui::PopTextWrapPos();
    }

    ImGui::Separator();
    const bool  unwrapping = d.import.state() == ui::PendingImport::State::Unwrapping;
    const char* blocked = loading                ? "The file is still loading."
                        : !model                 ? "Load a preview first."
                        : unwrapping             ? "Lightmap UVs are still being unwrapped; Place turns on when that finishes."
                        : stale                  ? "The settings changed since the preview: press Reload first."
                        : d.name[0] == '\0'      ? "Give the model a name."
                        : !s.session().is_open() ? "Open a level first."
                                                 : nullptr;
    const bool can_place = blocked == nullptr;
    char unwrap_label[80];
    std::snprintf(unwrap_label, sizeof unwrap_label, ICON_LC_LOADER "  Unwrapping lightmap UVs... %.0f s###place",
                  unwrapping ? d.import.unwrap_seconds() : 0.0);
    kit::BeginDisabled(!can_place, "why.import.cannot_place");
    if (kit::Button(ui::shown_text(unwrapping ? unwrap_label : ICON_LC_PACKAGE_PLUS "  Place in level###place"))
        || (can_place && d.place_when_loaded)) {
        d.place_when_loaded = false;
        if (place(s, d)) ImGui::CloseCurrentPopup();
    }
    if (blocked) kit::SetItemTooltip([&] { return kit::format("%s", blocked); });
    kit::EndDisabled();
    if (!s.session().is_open()) {
        ImGui::SameLine();
        kit::TextDisabled("Open a level first.");
    }
    ImGui::SameLine();
    if (kit::Button("Close")) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

void draw_import_status(Shell& s) {
    ImportDialog& d = g_dialog;
    if (d.result && (!s.session().is_open() || s.session().generation() != d.result_generation)) d.result.reset();
    if (d.result) {
        ImGui::PushTextWrapPos(0.f);
        kit::TextUnformatted(kit::text(d.result->line.c_str()));
        ImGui::PopTextWrapPos();
        if (d.result->offer_pick_materials) {
            if (kit::Button("Pick materials...", kit::Kind::Secondary, kit::Size::Sm)) {
                if (d.result->materials.size() == 1) {
                    pick_material(s, d, d.result->materials.front());
                } else {
                    ImGui::OpenPopup("##pick_import_material");
                }
            }
            kit::SetItemTooltip("Select the imported model and show its materials.");
            ImGui::SameLine();
        }
        const bool dismissed = kit::Button(ICON_LC_X "##dismiss_import_result", kit::Kind::Secondary, kit::Size::Sm);
        kit::SetItemTooltip("Dismiss this summary.");
        if (ImGui::BeginPopup("##pick_import_material")) {
            const std::size_t shown = std::min(d.result->materials.size(), kMaterialRowsShown * 2);
            ImGui::BeginChild("##pick_rows", {280.f, ImGui::GetFrameHeight() * static_cast<f32>(shown)});
            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(d.result->materials.size()));
            std::optional<std::size_t> chosen;
            while (clipper.Step()) {
                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                    const ImportedMaterialResult& made = d.result->materials[static_cast<std::size_t>(i)];
                    ImGui::PushID(i);
                    if (kit::MenuItem(kit::label(made.label.c_str()))) chosen = static_cast<std::size_t>(i);
                    ImGui::PopID();
                }
            }
            ImGui::EndChild();
            if (chosen) {
                pick_material(s, d, d.result->materials[*chosen]);
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
        if (dismissed) d.result.reset();
        ImGui::Separator();
    }
    const ui::PendingImport::State state = d.import.state();
    if (state == ui::PendingImport::State::None || d.placed) return;
    if (state == ui::PendingImport::State::Unwrapping) {
        kit::TextDisabled(kit::format(ICON_LC_LOADER "  %s: unwrapping lightmap UVs (%.0f s)", d.name, d.import.unwrap_seconds()));
    } else {
        kit::Text(kit::format(ICON_LC_CHECK "  %s: ready to place", d.name));
    }
    ImGui::SameLine();
    if (kit::Button("Open##import", kit::Kind::Secondary, kit::Size::Sm)) open_import_dialog(s);
    kit::SetItemTooltip("Reopen the Import Model dialog to place it.");
    ImGui::SameLine();
    const bool discard = kit::Button(ICON_LC_TRASH_2 "##discard_import", kit::Kind::Secondary, kit::Size::Sm);
    kit::SetItemTooltip("Discard this import.");
    if (discard) {
        d.import.discard();
        clear_preview(d);
        log(s, LogLevel::Info, std::string("Import of ") + d.name + " discarded.");
    }
    kit::SetItemTooltip("Discard this import (stops the unwrap).");
    ImGui::Separator();
}

void shutdown_import_dialog() {
    ImportDialog& d = g_dialog;
    if (d.pending.valid()) d.pending.wait();
    d.pending = {};
    d.abandoned.clear();   // waits for each
    d.import.discard();
}

}  // namespace echo::shell

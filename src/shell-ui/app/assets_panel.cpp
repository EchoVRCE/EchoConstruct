// The Assets panel: the project's imported models, where each is used, what it costs and whether its
// source file changed since it was imported. Reimport and Remove Unused go through the controller, each as one undo
// entry. A changed file is noticed by the import-source watcher (source_watch_ui), never by polling here.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include <cmath>

#include <lucide_icons.h>
#include <echo/foundation/primitives.hpp>
#include <echo/importers/model_import.hpp>
#include <ui/asset_refs.hpp>
#include <ui/blockout.hpp>
#include <ui/import_removal.hpp>
#include <ui/material_api.hpp>
#include <ui/probe_fit.hpp>
#include <ui/project_assets.hpp>
#include <ui/reimport_job.hpp>

#include <cstring>
#include <windows.h>
#include <commdlg.h>

#include "add_catalog.hpp"
#include "commands.hpp"
#include "guide_panel.hpp"
#include "object_templates.hpp"
#include "library_panel.hpp"
#include "panels.hpp"
#include "shell.hpp"
#include "source_watch_ui.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_mode.hpp"
#include "viewport_tools.hpp"

namespace echo::shell {
namespace {

namespace fs = std::filesystem;
struct Request {
    std::string name;
    bool        forced{};   // by hand: re-import even when the file's content is unchanged
};

struct AssetsPanel {
    std::optional<ui::ReimportJob> job;
    std::vector<ui::ReimportJob>   draining;   // dropped by a switch; each is kept until its load returns
    std::deque<Request>            queue;
    u64                            generation{};   // the session's when `queue` and `failed` were filled
    bool                           include_lights{};   // a dragged copy also gets the lights that came with the file
    u64                            changes_seen{};     // source_changes_seen() when `rows` were listed
    bool                           relist{};           // a record changed under an unchanged key: a restamp or a locate
    struct Failure { ui::SourceStamp file; std::string why; };
    std::map<std::string, Failure> failed;   // the file as it was when its re-import failed: not retried until it changes
    std::vector<ui::AssetRow>      rows;
    std::map<std::string, std::optional<std::string>> remove_why;   // per imported row, with `rows`: why Remove is refused
    std::string                    remove_next;   // removed after the table: rows point into the import list it changes
    std::tuple<u64, std::size_t, std::size_t, std::size_t, std::size_t, std::size_t> listed_for{};
};

AssetsPanel g_assets;
constexpr const char* kAssetPayload = "EMK2_IMPORTED_MODEL";   // the row's model name, unterminated

void report(Shell& s, const Status& status) {
    for (const Diagnostic& d : status.diagnostics()) {
        log(s, log_level(d), d.message);
    }
}

const ui::ImportSource* source_named(Shell& s, const std::string& name) {
    for (const ui::ImportSource& source : s.controller.import_sources()) {
        if (source.name == name) return &source;
    }
    return nullptr;
}

bool busy_with(const AssetsPanel& p, const std::string& name) {
    return (p.job && p.job->name() == name)
           || std::any_of(p.queue.begin(), p.queue.end(), [&](const Request& r) { return r.name == name; })
           || source_reimport_pending(ui::import_source_id(name));
}

void start_next(Shell& s, AssetsPanel& p) {
    while (!p.job && !p.queue.empty()) {
        const Request request = p.queue.front();
        p.queue.pop_front();
        const ui::ImportSource* source = source_named(s, request.name);
        if (source == nullptr) continue;
        if (!source->origin.not_chosen.empty()) {
            log(s, LogLevel::Warning, echo::path_utf8(source->origin.not_chosen.filename()) + " was not read: you have not chosen it on this PC. "
                                      "Find the file in Library > Mine, then the model updates from it.");
            continue;
        }
        p.job.emplace(s.session(), *source, request.forced);
        log(s, LogLevel::Info, "Re-importing " + p.job->name() + " from " + echo::path_utf8(p.job->origin().file.filename()) + "...");
    }
}

fs::path pick_moved_file(const fs::path& was) {
    wchar_t       buffer[MAX_PATH]{};
    const std::wstring name = was.filename().wstring();
    if (name.size() < MAX_PATH) std::copy(name.begin(), name.end(), buffer);
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = GetActiveWindow();
    ofn.lpstrFilter = L"Models (*.glb, *.gltf, *.obj, *.blend)\0*.glb;*.gltf;*.obj;*.blend\0All files\0*.*\0";
    ofn.lpstrFile = buffer;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_NOCHANGEDIR | OFN_FILEMUSTEXIST;
    return GetOpenFileNameW(&ofn) ? fs::path(buffer) : fs::path{};
}

void remember_failure(AssetsPanel& p, const ui::ReimportJob& job, std::string why) {
    p.failed[job.name()] = {ui::peek_source(job.origin().file).value_or(ui::SourceStamp{}), std::move(why)};
}

std::string first_blocking(const Status& status) {
    for (const Diagnostic& d : status.diagnostics()) {
        if (d.severity == Severity::Blocking) return d.message;
    }
    return "The re-import failed.";
}

void poll_job(Shell& s, AssetsPanel& p) {
    if (!p.job) return;
    ui::ReimportJob& job = *p.job;
    using Step = ui::ReimportJob::Step;
    switch (job.poll(s.controller)) {
    case Step::Reading:
    case Step::Unwrapping:
        return;
    case Step::Stale:
        log(s, LogLevel::Warning, "Re-import of " + job.name() + " discarded: the level or project it started under closed.");
        if (!job.settled()) p.draining.push_back(std::move(job));
        break;
    case Step::Unreadable:
        log(s, LogLevel::Error, "Could not read " + echo::path_utf8(job.origin().file) + "; " + job.name() + " was not re-imported.");
        remember_failure(p, job, "The file could not be read.");
        break;
    case Step::Unchanged:
        log(s, LogLevel::Info,
            echo::path_utf8(job.origin().file.filename()) + " was saved again with the same content; " + job.name() + " is up to date.");
        break;
    case Step::Failed:
        report(s, job.status());
        log(s, LogLevel::Error, job.name() + " was not re-imported; its placements are unchanged.");
        remember_failure(p, job, first_blocking(job.status()));
        break;
    case Step::Applied:
        p.failed.erase(job.name());
        report(s, job.status());
        log(s, LogLevel::Success, "Re-imported " + job.name() + "; its placements, materials and collision are kept.");
        break;
    }
    p.job.reset();
    p.relist = true;
}

// Queued requests and remembered failures belong to the session they were made in.
void follow_session(Shell& s, AssetsPanel& p) {
    if (s.session().generation() == p.generation) return;
    p.generation = s.session().generation();
    p.queue.clear();
    p.failed.clear();
}

// A failed re-import stays shown until its file is written again or the row stops being Changed.
void forget_settled_failures(AssetsPanel& p) {
    std::erase_if(p.failed, [&](const auto& failure) {
        const auto row = std::ranges::find(p.rows, failure.first, &ui::AssetRow::name);
        if (row == p.rows.end() || row->source == nullptr || row->state != ui::SourceState::Changed) return true;
        const std::optional<ui::SourceStamp> now = ui::peek_source(row->source->origin.file);
        return now && !(failure.second.file == *now);
    });
}

// The rows stat each source file, so they are listed again only when the document or the source records moved, or
// the watcher reported a file change: never on a timer.
void refresh_rows(Shell& s, AssetsPanel& p) {
    const model::Document& doc = s.controller.document();
    const auto& commands = s.session().commands();
    const auto  key = std::tuple{s.session().generation(), doc.resources.size(), doc.actors.size(), commands.undo_depth(),
                                 commands.redo_depth(), s.controller.import_sources().size()};
    const u64   changes = source_changes_seen();
    if (!p.relist && key == p.listed_for && changes == p.changes_seen) return;
    p.relist = false;
    p.listed_for = key;
    p.changes_seen = changes;
    p.rows = ui::list_project_assets(doc, s.controller.import_sources());
    forget_settled_failures(p);
    p.remove_why.clear();
    for (const ui::AssetRow& row : p.rows) {
        if (row.source != nullptr) p.remove_why.emplace(row.name, ui::import_in_use_reason(s.controller, row.name));
    }
}

std::string megabytes(std::size_t bytes) {
    char text[32];
    std::snprintf(text, sizeof text, "%.2f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    return text;
}

void coloured(ImU32 colour, const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, colour);
    kit::TextUnformatted(kit::gated_text(text.c_str()));
    ImGui::PopStyleColor();
}

void draw_source(const AssetsPanel& p, const ui::AssetRow& row) {
    if (row.source == nullptr) {
        coloured(tok::text_dim, "No source recorded");
        kit::SetItemTooltip("Imported before the project recorded source files. Import the file again to re-import it later.");
        return;
    }
    if (const std::optional<ui::BlockoutParams>& blockout = row.source->origin.blockout) {
        const std::string shape(ui::blockout_shape_label(blockout->shape));
        kit::Text(kit::format("Blockout %s", shape.c_str()));
        kit::SetItemTooltip("Made with Library > Shapes, not from a file. Select a copy to change its size in Details.");
        return;
    }
    const fs::path& file = row.source->origin.named_file();
    kit::TextUnformatted(kit::text(echo::path_utf8(file.filename()).c_str()));
    kit::SetItemTooltip([&] { return kit::format("%s", echo::path_utf8(file).c_str()); });
    if (p.job && p.job->name() == row.name) {
        coloured(tok::info, p.job->pending().state() == ui::PendingImport::State::None ? "Reading..." : "Unwrapping lightmap UVs...");
        return;
    }
    switch (row.state) {
        case ui::SourceState::Current: coloured(tok::text_dim, "Up to date"); break;
        case ui::SourceState::Changed:
            if (const auto failure = p.failed.find(row.name); failure != p.failed.end()) {
                coloured(tok::error, "Re-import failed");
                kit::SetItemTooltip([&] { return kit::format("%s\nSave the file again, or press Reimport, to try again.", failure->second.why.c_str()); });
            } else {
                coloured(tok::warn, "Changed on disk");
            }
            break;
        case ui::SourceState::Missing:
            if (row.source->origin.file.empty()) {
                coloured(tok::warn, "Not chosen yet");
                kit::SetItemTooltip("The map names this file, but you have not chosen it on this PC, so it was not read. Locate it once.");
                break;
            }
            coloured(tok::error, "File missing");
            kit::SetItemTooltip("Locate the file where it is now; the model re-imports from there.");
            break;
        case ui::SourceState::NotCurrent:
            coloured(tok::warn, "Not the file's last import");
            kit::SetItemTooltip("The project holds other geometry than the file's last import (an undo). Reimport to bring it back.");
            break;
        case ui::SourceState::NotRecorded: break;
    }
}

void draw_row(Shell& s, AssetsPanel& p, const ui::AssetRow& row) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    kit::TextUnformatted(kit::text(row.name.c_str()));
    kit::SetItemTooltip([&] { return kit::format("%zu mesh part(s), %zu material(s), %zu texture(s). Drag it into the viewport to place a copy.",
                          row.meshes.size(), row.materials.size(), row.textures.size()); });
    if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID)) {
        ImGui::SetDragDropPayload(kAssetPayload, row.name.data(), row.name.size());
        kit::Text(kit::format(ICON_LC_PACKAGE " %s", row.name.c_str()));
        kit::TextDisabled(kit::format(p.include_lights ? "Release in the viewport to place a copy with the file's lights"
                                             : "Release in the viewport to place a copy"));
        ImGui::EndDragDropSource();
    }

    ImGui::TableNextColumn();
    if (row.unused) {
        coloured(tok::warn, "Unused");
        kit::SetItemTooltip("No object uses it. It is left out of the export; Remove Unused deletes it from the project.");
    } else {
        kit::Text(kit::format("Used by %zu", row.placements));
        ImGui::SameLine();
        ImGui::PushID(row.name.c_str());
        if (kit::Button("Go to", kit::Kind::Secondary, kit::Size::Sm, "assets.used_by")) {
            const std::vector<ActorId> users = ui::import_users(s.controller, row.name);
            s.controller.select(users, ui::SelectMode::Replace);
            frame_selection(s);
        }
        ImGui::PopID();
    }

    ImGui::TableNextColumn();
    kit::Text(kit::format("%zu tris", row.triangles));
    kit::SetItemTooltip([&] { return kit::format("%zu vertices in %zu part(s)", row.vertices, row.meshes.size()); });

    ImGui::TableNextColumn();
    kit::TextUnformatted(kit::text(megabytes(row.bytes).c_str()));

    ImGui::TableNextColumn();
    if (row.lightmap_uv_parts == row.meshes.size()) {
        coloured(tok::ok, "Ready");
    } else {
        coloured(tok::warn, row.lightmap_uv_parts == 0 ? "None (unlit)" : std::to_string(row.lightmap_uv_parts) + " of " + std::to_string(row.meshes.size()));
        kit::SetItemTooltip("Parts without lightmap UVs cannot be baked and render unlit.");
    }

    ImGui::TableNextColumn();
    if (row.placements == 0) {
        coloured(tok::text_dim, "-");
    } else if (row.collision_none == 0) {
        kit::TextUnformatted("Solid");
    } else {
        kit::Text(kit::format("%zu of %zu None", row.collision_none, row.placements));
    }

    ImGui::TableNextColumn();
    draw_source(p, row);

    ImGui::TableNextColumn();
    const bool can = row.source != nullptr && !row.source->origin.blockout && row.state != ui::SourceState::Missing && !busy_with(p, row.name);
    ImGui::PushID(row.name.c_str());
    kit::BeginDisabled(!can, "why.assets.reimport_blocked");
    if (kit::Button(ICON_LC_REFRESH_CW "  Reimport", kit::Kind::Secondary, kit::Size::Sm)) {
        p.failed.erase(row.name);
        p.queue.push_back({row.name, true});
    }
    kit::EndDisabled();
    kit::SetItemTooltip("Reads the file again and updates every placement's geometry. Placements, materials and collision are kept; undo reverts it.");
    if (row.source != nullptr) {
        ImGui::SameLine();
        bool always = row.source->auto_reimport;
        if (kit::Checkbox(kit::label("Reimport when the file changes"), &always)) set_model_auto_reimport(s, row.name, always);
        kit::SetItemTooltip("On: a change to the file reimports this model right away. Off: a note asks first.");
        const auto refused = p.remove_why.find(row.name);
        const char* why = busy_with(p, row.name)                                    ? "It is re-importing; wait for it to finish."
                          : refused != p.remove_why.end() && refused->second.has_value() ? refused->second->c_str()
                                                                                       : nullptr;
        ImGui::SameLine();
        if (kit::Button(ICON_LC_TRASH_2 "  Remove", kit::Kind::Secondary, kit::Size::Sm, "assets.remove", ui::shown_text(why))) {
            p.remove_next = row.name;
        }
    }
    if (row.source != nullptr && !busy_with(p, row.name) && (row.state == ui::SourceState::Missing || p.failed.contains(row.name))) {
        ImGui::SameLine();
        if (kit::Button(ICON_LC_FOLDER_SEARCH "  Locate the file...", kit::Kind::Secondary, kit::Size::Sm)) locate_model(s, row.name);
        kit::SetItemTooltip("The file moved or could not be read: pick it where it is now, and the model re-imports from it.");
    }
    ImGui::PopID();
}

int g_empty_state_frame = -1;

void draw_empty_state(Shell& s) {
    g_empty_state_frame = ImGui::GetFrameCount();
    ImGui::Spacing();
    kit::EmptyState(ICON_LC_PACKAGE, ui::shown_text(ui_text("assets.empty")), nullptr);
    if (kit::Button(ICON_LC_IMPORT "  Import a model...", kit::Kind::Primary, kit::Size::Sm, "library.import")) open_import_dialog(s);
    ImGui::SameLine();
    if (kit::Button(ICON_LC_BOOK_OPEN "  Learn how", kit::Kind::Secondary, kit::Size::Sm, "assets.learn")) show_guide_section("Import meshes and materials");
}

void draw_assets(Shell& s) {
    AssetsPanel& p = g_assets;
    follow_session(s, p);
    if (!s.session().is_open()) {
        kit::TextDisabled("Open a level or project to see its imported models.");
        return;
    }
    refresh_rows(s, p);
    start_next(s, p);

    std::size_t unused = 0, unused_bytes = 0;
    for (const ui::AssetRow& row : p.rows) {
        if (!row.unused) continue;
        ++unused;
        unused_bytes += row.bytes;
    }
    if (!new_frame()) {
        // The Library's header has its own Import button; classic's Assets panel needs one here.
        if (kit::Button(ICON_LC_IMPORT "  Import...", kit::Kind::Secondary, kit::Size::Sm, "library.import")) open_import_dialog(s);
        ImGui::SameLine();
    }
    kit::BeginDisabled(unused == 0, "why.assets.no_unused");
    static std::string remove;
    remove.assign(ICON_LC_TRASH_2 " Remove unused (");
    remove += std::to_string(unused);
    remove += ')';
    if (kit::Button(ui::shown_text(remove.c_str()))) {
        const Status status = s.controller.remove_unused_imports();
        report(s, status);
        if (status.ok()) log(s, LogLevel::Info, "Removed " + std::to_string(unused) + " unused model(s), " + megabytes(unused_bytes) + ". Undo brings them back.");
    }
    kit::EndDisabled();
    kit::SetItemTooltip("Deletes the imported models no object uses, with the materials and textures only they use. Undo brings them back.");
    ImGui::SameLine();
    kit::Checkbox(kit::label("Include the file's lights"), &p.include_lights);
    kit::SetItemTooltip("A model dragged into the viewport also gets new copies of the lights that came with its file, "
                          "placed around it as they sit around the original.");

    if (p.rows.empty()) {
        draw_empty_state(s);
        return;
    }
    constexpr ImGuiTableFlags kFlags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Resizable
                                       | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit;
    if (!ImGui::BeginTable("assets", 8, kFlags)) return;
    ImGui::TableSetupScrollFreeze(0, 1);
    kit::TableSetupColumn(kit::label("Model"), ImGuiTableColumnFlags_WidthStretch);
    for (const char* column : {"Used", "Triangles", "Size", "Lightmap UVs", "Collision", "Source", ""}) kit::TableSetupColumn(kit::label(column));
    ImGui::TableHeadersRow();
    for (const ui::AssetRow& row : p.rows) draw_row(s, p, row);
    ImGui::EndTable();
    if (!p.remove_next.empty()) {
        const std::string name = std::move(p.remove_next);
        p.remove_next.clear();
        const Status status = ui::remove_import(s.controller, name);
        report(s, status);
        if (status.ok()) log(s, LogLevel::Info, "Removed the model '" + name + "' from the project. Undo brings it back.");
    }
}

const PanelRegistration kAssetsPanel{{
    .id = "Assets",
    .title = "Assets",
    .icon = ICON_LC_PACKAGE,
    .slot = DockSlot::Bottom,
    .order = 1,
    .body = draw_assets,
    .alias_of = "Library",
    .alias_tab = static_cast<int>(LibraryTab::Imported),
}};

}  // namespace

void draw_assets_body(Shell& s) { draw_assets(s); }


void tick_assets_panel(Shell& s) {
    AssetsPanel& p = g_assets;
    std::erase_if(p.draining, [](const ui::ReimportJob& job) { return job.settled(); });
    poll_job(s, p);
    follow_session(s, p);
}

namespace {
// The object just placed, when it is a picture, moves flat onto `spot`.
Status hang_placed(ui::EditorController& c, const ui::PictureSpot& spot) {
    if (c.selection().actors().empty()) return {};
    const model::Document&    doc = c.document();
    const ActorId             placed = c.selection().actors().front();
    const std::vector<ActorId> drawing = ui::drawing_objects(c, std::span(&placed, 1));   // a moving model's root draws nothing itself
    if (drawing.size() != 1) return {};
    const std::optional<ResourceId> mesh = ui::import_mesh_of(c, drawing.front());
    const model::Resource* const    resource = mesh ? model::find_resource(doc, *mesh) : nullptr;
    const auto* const               panel = resource != nullptr ? std::get_if<model::MeshBody>(&resource->body) : nullptr;
    if (panel == nullptr || !ui::is_picture_panel(*panel)) return {};
    const Trs pose = ui::hung_picture(*panel, spot, model::find_actor(doc, placed)->transform.scale);
    return c.move_actors(std::span(&placed, 1), std::span(&pose, 1));
}

void place_copy(Shell& s, const ui::AssetRow& row, Vec3 at, const std::optional<ui::PictureSpot>& spot, bool with_lights) {
    const model::Document& doc = s.controller.document();
    std::vector<u64>       meshes;
    for (const ResourceId id : row.meshes) {
        const auto r = std::ranges::find(doc.resources, id, &model::Resource::id);
        if (r != doc.resources.end()) meshes.push_back(static_cast<u64>(r->name));
    }
    const std::string name = row.name;   // the placement lists the rows again
    ui::BatchScope    step(s.controller, "Place " + name, false);
    const Status      status = s.controller.place_import_instance(meshes, name, at, with_lights);
    report(s, status);
    if (!status.ok()) return step.rollback();
    if (spot) {
        if (const Status hung = hang_placed(s.controller, *spot); !hung.ok()) report(s, hung);
    }
    step.commit();
    log(s, LogLevel::Info, "Placed a copy of " + name + ". It is lit by probes and sun until the next bake.");
}
}  // namespace

std::optional<ui::PictureSpot> picture_spot_at(const Shell& s, ImVec2 pixel) {
    const std::optional<ui::SurfaceHit> hit = viewport_hit_at(s, pixel);
    if (!hit) return std::nullopt;
    return ui::picture_spot(hit->point, hit->normal, s.viewport.camera.up(), s.viewport.camera.forward());
}

void accept_asset_drop(Shell& s, ImVec2 image_origin) {
    if (!ImGui::BeginDragDropTarget()) return;
    if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(kAssetPayload); payload && payload->DataSize > 0) {
        const std::string name(static_cast<const char*>(payload->Data), static_cast<std::size_t>(payload->DataSize));
        const auto row = std::ranges::find(g_assets.rows, name, &ui::AssetRow::name);
        if (row != g_assets.rows.end()) {
            const ImVec2 mouse = ImGui::GetIO().MousePos;
            const ImVec2 pixel(mouse.x - image_origin.x, mouse.y - image_origin.y);
            place_copy(s, *row, viewport_surface_under(s, pixel.x, pixel.y), picture_spot_at(s, pixel), g_assets.include_lights);
        }
    }
    if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(kPropModelPayload); payload && payload->DataSize == sizeof(std::size_t)) {
        std::size_t index{};
        std::memcpy(&index, payload->Data, sizeof index);
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        drop_prop_model(s, index, viewport_surface_under(s, mouse.x - image_origin.x, mouse.y - image_origin.y));
    }
    ImGui::EndDragDropTarget();
}

std::vector<std::string> model_tiles(Shell& s) {
    follow_session(s, g_assets);
    if (!s.session().is_open()) return {};
    refresh_rows(s, g_assets);
    std::vector<std::string> names;
    for (const ui::AssetRow& row : g_assets.rows) names.push_back(row.name);
    return names;
}

void place_model_tile(Shell& s, const std::string& name, Vec3 at, const std::optional<ui::PictureSpot>& spot, bool with_lights) {
    const auto row = std::ranges::find(g_assets.rows, name, &ui::AssetRow::name);
    if (row != g_assets.rows.end()) place_copy(s, *row, at, spot, with_lights);
}

void reread_model(Shell&, const std::string& name) {
    if (busy_with(g_assets, name)) return;
    g_assets.failed.erase(name);
    g_assets.queue.push_back({name, true});
}

void remove_model(Shell& s, const std::string& name) { report(s, ui::remove_import(s.controller, name)); }

ModelFile model_file(Shell& s, const std::string& name) {
    refresh_rows(s, g_assets);
    const auto row = std::ranges::find(g_assets.rows, name, &ui::AssetRow::name);
    if (row == g_assets.rows.end() || row->source == nullptr || row->source->origin.blockout) return {};
    return {.known = true, .missing = row->state == ui::SourceState::Missing, .busy = busy_with(g_assets, name), .auto_reimport = row->source->auto_reimport,
            .lights = !row->source->placement || !row->source->placement->lights.empty()};
}

void set_model_auto_reimport(Shell& s, const std::string& name, bool on) {
    s.controller.set_import_auto_reimport(name, on);
    log(s, LogLevel::Info, on ? "A change to " + name + "'s file now reimports it without asking. Saved with the map."
                              : "A change to " + name + "'s file now asks before reimporting.");
}

bool locate_model(Shell& s, const std::string& name) {
    const auto& sources = s.controller.import_sources();
    const auto  source = std::ranges::find(sources, name, &ui::ImportSource::name);
    if (source == sources.end()) return false;
    const fs::path picked = pick_moved_file(source->origin.named_file());
    if (picked.empty()) return false;
    const Status located = s.controller.locate_import_source(name, picked);
    if (!located.ok()) {
        report(s, located);
        return false;
    }
    note_import_sources_changed(s);   // C-I3: watch the new folder even if this reimport fails
    g_assets.relist = true;
    reread_model(s, name);
    return true;
}

void shutdown_assets_panel() {
    g_assets.job.reset();
    g_assets.draining.clear();
    g_assets.queue.clear();
}

// Add > Blockout shapes (FW 3.13): a shape is an editor-made import record, so it lives with the project's assets.
namespace {

// The shape stands on the clicked surface. With grid snap on, its sizes and its spot on the floor plan snap.
bool add_blockout_shape(Shell& s, ui::BlockoutShape shape, const AddPlace& place) {
    const f32 grid = s.snap ? s.snap_move : 0.f;
    Trs       at;
    at.pos = place.at ? *place.at : viewport_centre_surface(s);
    if (grid > 0.f) {
        at.pos.x = std::round(at.pos.x / grid) * grid;
        at.pos.z = std::round(at.pos.z / grid) * grid;
    }
    const Status status = ui::add_blockout(s.controller, ui::snap_blockout(ui::default_blockout(shape), grid), at);
    for (const Diagnostic& d : status.diagnostics()) log(s, log_level(d), d.message);
    return status.ok();
}

template <ui::BlockoutShape Shape>
bool add_shape(Shell& s, const AddPlace& place) {
    return add_blockout_shape(s, Shape, place);
}

constexpr std::string_view kBlockoutCategory = "Blockout shapes";

const AddRowRegistration kAddBox{{"blockout.box", "Box", ICON_LC_BOX, kBlockoutCategory, "op:create", AddKind::Direct,
                                  add_shape<ui::BlockoutShape::Box>, nullptr, nullptr, 10}};
const AddRowRegistration kAddRamp{{"blockout.ramp", "Ramp", ICON_LC_TRIANGLE_RIGHT, kBlockoutCategory, "op:create", AddKind::Direct,
                                   add_shape<ui::BlockoutShape::Ramp>, nullptr, nullptr, 20}};
const AddRowRegistration kAddStairs{{"blockout.stairs", "Stairs", ICON_LC_CHART_NO_AXES_GANTT, kBlockoutCategory, "op:create",
                                     AddKind::Direct, add_shape<ui::BlockoutShape::Stairs>, nullptr, nullptr, 30}};
const AddRowRegistration kAddCylinder{{"blockout.cylinder", "Cylinder", ICON_LC_CYLINDER, kBlockoutCategory, "op:create",
                                       AddKind::Direct, add_shape<ui::BlockoutShape::Cylinder>, nullptr, nullptr, 40}};
const AddRowRegistration kAddWedge{{"blockout.wedge", "Wedge", ICON_LC_TRIANGLE, kBlockoutCategory, "op:create", AddKind::Direct,
                                    add_shape<ui::BlockoutShape::Wedge>, nullptr, nullptr, 50}};
const AddRowRegistration kAddFloor{{"blockout.floor", "Floor", ICON_LC_GRID_2X2, kBlockoutCategory, "op:create", AddKind::Direct,
                                    add_shape<ui::BlockoutShape::Floor>, nullptr, nullptr, 60}};
const AddRowRegistration kAddArch{{"blockout.arch", "Arch", ICON_LC_DOOR_OPEN, kBlockoutCategory, "op:create", AddKind::Direct,
                                   add_shape<ui::BlockoutShape::Arch>, nullptr, nullptr, 70}};

}  // namespace

}  // namespace echo::shell

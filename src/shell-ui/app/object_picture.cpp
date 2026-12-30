#include "object_picture.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <future>
#include <span>
#include <utility>

#include <lucide_icons.h>

#include <echo/document-model/document.hpp>
#include <ui/app_jobs.hpp>
#include <ui/controller.hpp>
#include <ui/object_names.hpp>
#include <ui/picture_panel.hpp>
#include <ui/project_assets.hpp>
#include <ui/screen_catalog.hpp>
#include <ui/screen_edits.hpp>
#include <ui/shell_layout.hpp>

#include "commands.hpp"
#include "gizmo_overlay.hpp"
#include "hierarchy_state.hpp"
#include "shell.hpp"

namespace echo::shell {
namespace {

namespace fs = std::filesystem;
using ui::PicturePlace;
using SlotImport = ui::EditorController::SlotImport;

constexpr const char* kPutPicture = "Change the picture";

struct PictureJob {
    std::string               name;
    fs::path                  written;   // the editor wrote this file itself, only for this job
    std::vector<ActorId>      objects;
    std::vector<PicturePlace> places;
    std::function<void(Shell&)> hang;
    u64                       generation{};
    std::future<Result<std::vector<SlotImport>>> pictures;   // one for each place
};
std::optional<PictureJob> g_job;

struct ScreenJob {
    std::string  name;
    fs::path     written;   // as in PictureJob
    ScreenTarget screen;
    u64          generation{};
    std::future<Result<ui::screen_edits::OwnImage>> picture;
};
std::optional<ScreenJob> g_screen_job;

std::string first_reason(std::span<const Diagnostic> diagnostics) {
    const auto blocking = std::ranges::find(diagnostics, Severity::Blocking, &Diagnostic::severity);
    return blocking != diagnostics.end() ? blocking->message : "The picture could not be used.";
}

bool file_exists(const fs::path& file) {
    std::error_code ec;
    return !file.empty() && fs::exists(file, ec);
}

const ui::ImportSource* import_with(const Shell& s, u64 material) {
    for (const ui::ImportSource& source : s.controller.import_sources())
        if (std::ranges::find(source.materials, material, &std::pair<u64, std::string>::first) != source.materials.end()) return &source;
    return nullptr;
}

std::string material_name(const Shell& s, u64 material) {
    if (const ui::ImportSource* source = import_with(s, material))
        return std::ranges::find(source->materials, material, &std::pair<u64, std::string>::first)->second;
    const std::string_view name = s.controller.session().names().lookup(material);
    return name.empty() ? std::string() : ui::plain_object_name(name);
}

// The file a map's own picture came from, so that Reload works with it; else its picture as a PNG.
Result<fs::path> file_of(const Shell& s, u64 material, fs::path& written) {
    const auto failed = [](std::span<const Diagnostic> why) { return Result<fs::path>(std::vector<Diagnostic>(why.begin(), why.end())); };
    const Result<PicturePlace> place = ui::picture_place(s.controller, material);
    if (place.has_value()) {
        const Result<ui::EditorController::MaterialSlot> slot = s.controller.material_slot(place.value().ref, place.value().input);
        if (!slot.has_value()) return failed(slot.diagnostics());
        if (slot.value().source && file_exists(slot.value().source->file)) return slot.value().source->file;
    }
    // A material no object draws has no place: the picture's own copy in the map was deleted.
    const Result<std::vector<u8>> png = place.has_value() ? s.controller.material_slot_png(place.value().ref, place.value().input)
                                                          : ui::picture_panel_png(s.controller.document(), material);
    if (!png.has_value()) return failed(png.diagnostics());
    std::error_code ec;
    written = fs::temp_directory_path(ec) / ("EchoConstruct_picture_" + std::to_string(material) + ".png");
    std::ofstream out(written, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(png.value().data()), static_cast<std::streamsize>(png.value().size()));
    if (!out.flush()) {
        const Diagnostic why{Severity::Blocking, "TEX.PICTURE.WRITE", "The picture could not be written to " + echo::path_utf8(written) + ".", {}, {}};
        return failed(std::span(&why, 1));
    }
    return written;
}

bool same_encoding(const PicturePlace& a, const PicturePlace& b) {
    const auto with_alpha = [](const PicturePlace& p) { return p.census ? importers::alpha_format_alternative(*p.census) : std::nullopt; };
    return a.format == b.format && a.role == b.role && with_alpha(a) == with_alpha(b);
}

Result<std::vector<SlotImport>> read_for(const std::vector<PicturePlace>& places, const fs::path& file) {
    std::vector<SlotImport> pictures;
    for (const PicturePlace& place : places) {
        const auto same = std::ranges::find_if(places, [&](const PicturePlace& p) { return same_encoding(p, place); });
        if (const auto at = static_cast<std::size_t>(same - places.begin()); at < pictures.size()) {
            pictures.push_back(SlotImport(pictures[at]));
            continue;
        }
        Result<SlotImport> read = ui::EditorController::import_slot_file(file, place.format, place.role, place.census);
        if (!read.has_value()) return Result<std::vector<SlotImport>>(std::vector<Diagnostic>(read.diagnostics().begin(), read.diagnostics().end()));
        pictures.push_back(std::move(read.value()));
    }
    return pictures;
}

// message() takes plain functions, so what its buttons need waits here.
struct Done {
    std::string                 step;
    std::function<void(Shell&)> instead;
};
Done g_done;

bool take_back(Shell& s) {
    const bool last = s.controller.undo_label() == g_done.step;
    if (last) run_command(s, Command::Undo);
    else message(s, "This isn't the last change any more. Ctrl+Z takes changes back one by one.");
    return last;
}

constexpr const char* kHangInstead = "Hang it here instead";

void refuse(Shell& s, const std::string& why, std::function<void(Shell&)> hang) {
    if (!hang) return message(s, why);
    g_done.instead = std::move(hang);
    message(s, why, kHangInstead, [](Shell& shell) { std::exchange(g_done.instead, {})(shell); });
}

bool others_change(const Shell& s, const PictureJob& job) {
    return std::ranges::any_of(job.places, [&](const PicturePlace& place) {
        if (place.scope != codecs::EditScope::Everywhere) return false;
        return std::ranges::any_of(s.controller.document().actors, [&](const model::Actor& a) {
            return ui::import_mesh_of(s.controller, a.id) && std::ranges::find(job.objects, a.id) == job.objects.end() && wears(s, a.id, place.ref.stock);
        });
    });
}

void ask_part(Shell& s, std::vector<ActorId> objects, std::vector<PicturePlace> places, PictureSource source) {
    const std::vector<ui::EditorController::PropMaterialSlot> parts = s.controller.prop_material_slots(objects.front());
    ChooseSpec spec;
    spec.title = "Where does " + source.name + " go?";
    spec.rows.push_back({0, "On the whole object", {}, ICON_LC_BOX});
    for (std::size_t i = 0; i < places.size(); ++i) {
        const auto part = std::ranges::find(parts, places[i].ref.stock, &ui::EditorController::PropMaterialSlot::material);
        spec.rows.push_back({i + 1, "Part " + std::to_string(part - parts.begin() + 1), material_name(s, places[i].ref.stock), ICON_LC_PALETTE});
    }
    spec.on_pick = [objects = std::move(objects), places = std::move(places), source = std::move(source)](Shell& shell, u64 key) {
        put_picture_into(shell, objects, key == 0 ? places : std::vector{places[static_cast<std::size_t>(key - 1)]}, source);
    };
    choose(s, std::move(spec));
}

std::string why_not_on_screen(const Shell& s, const std::optional<ScreenTarget>& screen) {
    if (!screen) return "The game adds this screen while you play, so a picture can't go on it here.";
    if (actor_locked(s, screen->actor)) return "That screen is locked. Unlock it in Scene first.";
    if (screen->editable) return {};
    const std::vector<ui::ScreenEntry>& screens = screen_catalog().level;
    const auto entry = std::ranges::find(screens, screen->row, &ui::ScreenEntry::row);
    return entry != screens.end() && !entry->reason.empty() ? entry->reason : "This screen can't be changed.";
}

void tick_screen_picture(Shell& s) {
    if (!g_screen_job || s.controller.material_edit_open() || g_screen_job->picture.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    ScreenJob job = std::move(*g_screen_job);
    g_screen_job.reset();
    Result<ui::screen_edits::OwnImage> picture = job.picture.get();
    std::error_code                    ec;
    if (!job.written.empty()) fs::remove(job.written, ec);
    if (job.generation != s.controller.document_generation()) return;
    if (!picture.has_value()) return message(s, first_reason(picture.diagnostics()));
    picture.value().file = echo::path_from_utf8(job.name);   // the new part of the screen is called after it
    const Result<ui::screen_edits::Added> added =
        ui::screen_edits::add_own_image(s.controller, job.screen.actor, job.screen.actor_row, {}, std::move(picture.value()));
    if (!added.has_value()) return message(s, first_reason(added.diagnostics()));
    say_done(s, job.name + " is on " + job.screen.name + " now." + (job.screen.shared ? " Its copies show it too." : ""));
}

}  // namespace

void say_done(Shell& s, const std::string& text, std::string_view label, std::function<void(Shell&)> instead) {
    g_done = {s.controller.undo_label(), std::move(instead)};
    message(s, text, "Undo", [](Shell& shell) { take_back(shell); }, label, [](Shell& shell) {
        const auto run = std::exchange(g_done.instead, {});
        if (take_back(shell)) run(shell);
    });
}

PictureSource picture_from_file(fs::path file) { return {.name = echo::path_utf8(file.filename()), .file = std::move(file)}; }

std::optional<PictureSource> picture_of_material(const Shell& s, u64 material) {
    if (import_with(s, material) == nullptr) return std::nullopt;
    const Result<PicturePlace> place = ui::picture_place(s.controller, material);
    if (!place.has_value() || place.value().picture == 0) return std::nullopt;
    return PictureSource{.name = material_name(s, material), .material = material};
}

std::optional<PictureSource> picture_of_import(const Shell& s, std::string_view name) {
    const ui::ImportSources& sources = s.controller.import_sources();
    const auto               found = std::ranges::find(sources, name, &ui::ImportSource::name);
    if (found == sources.end() || found->materials.size() != 1 || found->meshes.size() != 1) return std::nullopt;
    const auto mesh = std::ranges::find_if(s.controller.document().resources, [&](const model::Resource& r) {
        return r.kind == model::ResourceKind::Mesh && static_cast<u64>(r.name) == found->meshes.front();
    });
    const auto* const body = mesh != s.controller.document().resources.end() ? std::get_if<model::MeshBody>(&mesh->body) : nullptr;
    if (body == nullptr || !ui::is_picture_panel(*body)) return std::nullopt;
    return PictureSource{.name = found->name, .material = found->materials.front().first};
}

std::vector<PictureSource> imported_pictures(const Shell& s) {
    std::vector<PictureSource> pictures;
    for (const ui::ImportSource& source : s.controller.import_sources())
        if (std::optional<PictureSource> picture = picture_of_import(s, source.name)) pictures.push_back(std::move(*picture));
    return pictures;
}

bool wears(const Shell& s, ActorId object, u64 material) {
    const std::vector<ui::EditorController::PropMaterialSlot> parts = s.controller.prop_material_slots(object);
    return std::ranges::find(parts, material, &ui::EditorController::PropMaterialSlot::material) != parts.end();
}

void put_picture_on(Shell& s, std::vector<ActorId> objects, std::optional<u32> part, PictureSource source) {
    objects = ui::drawing_objects(s.controller, objects);
    Result<std::vector<PicturePlace>> places = ui::picture_places(s.controller, objects, part);
    if (!places.has_value()) return refuse(s, first_reason(places.diagnostics()), std::move(source.hang));
    if (!part && objects.size() == 1 && places.value().size() > 1) return ask_part(s, std::move(objects), std::move(places.value()), std::move(source));
    put_picture_into(s, std::move(objects), std::move(places.value()), std::move(source));
}

void put_picture_into(Shell& s, std::vector<ActorId> objects, std::vector<PicturePlace> places, PictureSource source) {
    if (g_job) return message(s, g_job->name + " is still being read. Try again in a moment.");
    PictureJob job{.name = std::move(source.name), .objects = std::move(objects), .places = std::move(places), .hang = std::move(source.hang), .generation = s.controller.document_generation()};
    fs::path   file = std::move(source.file);
    if (file.empty()) {
        Result<fs::path> found = file_of(s, source.material, job.written);
        if (!found.has_value()) return message(s, first_reason(found.diagnostics()));
        file = std::move(found.value());
    }
    job.pictures = ui::app_async([places = job.places, file = std::move(file)] { return read_for(places, file); });
    g_job = std::move(job);
}

void put_picture_on_screen(Shell& s, ActorId clicked, PictureSource source) {
    const std::optional<ScreenTarget> screen = screen_target(s, clicked);
    if (const std::string why = why_not_on_screen(s, screen); !why.empty()) return message(s, why);
    if (g_screen_job) return message(s, g_screen_job->name + " is still being read. Try again in a moment.");
    ScreenJob job{.name = std::move(source.name), .screen = *screen, .generation = s.controller.document_generation()};
    fs::path  file = std::move(source.file);
    if (file.empty()) {
        Result<fs::path> found = file_of(s, source.material, job.written);
        if (!found.has_value()) return message(s, first_reason(found.diagnostics()));
        file = std::move(found.value());
    }
    job.picture = ui::app_async([file = std::move(file)] { return ui::screen_edits::encode_own_image(file); });
    g_screen_job = std::move(job);
}

void tick_object_picture(Shell& s) {
    tick_screen_picture(s);
    if (!g_job || s.controller.material_edit_open() || g_job->pictures.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    PictureJob job = std::move(*g_job);
    g_job.reset();
    Result<std::vector<SlotImport>> pictures = job.pictures.get();
    const bool                      other_map = job.generation != s.controller.document_generation();
    std::erase_if(job.objects, [&](ActorId id) { return model::find_actor(s.controller.document(), id) == nullptr; });
    if (!other_map && !job.objects.empty()) {
        if (!pictures.has_value()) {
            refuse(s, first_reason(pictures.diagnostics()), std::move(job.hang));
        } else {
            if (!job.written.empty())
                for (SlotImport& picture : pictures.value()) picture.stamp = {};   // nothing to reload it from later
            const Status put = ui::put_picture(s.controller, job.objects, job.places, std::move(pictures.value()), kPutPicture);
            if (!put.ok()) {
                refuse(s, first_reason(put.diagnostics()), std::move(job.hang));
            } else {
                const std::string where = job.objects.size() == 1 ? ui::shown_object_name(*model::find_actor(s.controller.document(), job.objects.front()))
                                                                  : std::to_string(job.objects.size()) + " objects";
                const char* const other = job.hang ? kHangInstead : "";
                say_done(s, job.name + " is on " + where + " now." + (others_change(s, job) ? " Its copies show it too." : ""), other, std::move(job.hang));
            }
        }
    }
    std::error_code ec;
    if (!job.written.empty()) fs::remove(job.written, ec);
}

}  // namespace echo::shell

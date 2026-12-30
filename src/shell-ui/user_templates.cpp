#include <ui/user_templates.hpp>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <system_error>

#include <echo/foundation/app_data.hpp>
#include <echo/foundation/outside_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/persistence/project.hpp>
#include <ui/controller.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/map_files.hpp>
#include <ui/publish_info.hpp>
#include "material_sidecar.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj_core.h>

namespace echo::ui {
namespace fs = std::filesystem;
namespace {

constexpr std::string_view kProjectExtension = ".emk2";
constexpr std::string_view kTemplateFacts = "template.tsv";   // "level\t<map name>"; not a sidecar of the project

std::optional<fs::path> g_templates_root, g_maps_root;
fs::path                g_maps_home;

fs::path env_folder(const wchar_t* name) {
    const wchar_t* value = _wgetenv(name);
    return value != nullptr && *value != L'\0' ? fs::path(value) : fs::path();
}

Status refused(std::string code, std::string message) {
    Status status;
    status.add({Severity::Blocking, std::move(code), std::move(message), {}, {}});
    return status;
}

Result<fs::path> failed_with(const Status& why) {
    return Result<fs::path>(std::vector<Diagnostic>(why.diagnostics().begin(), why.diagnostics().end()));
}

Status dir_write(const fs::path& folder) {
    return refused("SETUP.DIR_WRITE", "The editor cannot write to " + echo::path_utf8(folder)
                                          + ". Make sure that folder exists and that your account may write to it, then try again.");
}

// A name Windows accepts as a folder and file name.
std::string file_name_of(std::string_view wanted) {
    std::string name;
    for (const char ch : wanted) {
        const bool bad = static_cast<unsigned char>(ch) < 32 || std::string_view("<>:\"/\\|?*").find(ch) != std::string_view::npos;
        name += bad ? '_' : ch;
    }
    while (!name.empty() && (name.back() == ' ' || name.back() == '.')) name.pop_back();
    while (!name.empty() && name.front() == ' ') name.erase(name.begin());
    return name;
}

// `name`, or "name 2", "name 3"... when a folder of that name is already under `root`.
std::string free_name(const fs::path& root, const std::string& name) {
    std::error_code ec;
    std::string     candidate = name;
    for (int n = 2; fs::exists(root / path_from_utf8(candidate), ec); ++n) candidate = name + " " + std::to_string(n);
    return candidate;
}

// No map is kept there. The exports of a map that was never saved may be: they belong to it.
bool is_free(const fs::path& folder) {
    std::error_code ec;
    if (!fs::exists(folder, ec)) return true;
    fs::directory_iterator files(folder, ec);
    return !ec && std::none_of(fs::begin(files), fs::end(files), [](const fs::directory_entry& e) { return is_map_file(e.path()); });
}

fs::path usual_maps_dir() {
    const fs::path documents = documents_dir();
    return app_data_place("Maps", documents.empty() ? fs::path() : documents / "EchoConstruct" / "Maps");
}

// Copies each sidecar of `project` beside `to_project`, its "<stem>." prefix swapped for the new stem.
bool copy_sidecars(const fs::path& project, const fs::path& to_project) {
    const std::string from_stem = echo::path_utf8(project.stem());
    const std::string to_stem = echo::path_utf8(to_project.stem());
    std::vector<fs::path> sidecars = project_sidecars(project);
    if (g_template_mutant_sidecar_list) {
        sidecars.clear();
        for (const char* fixed : {".mode", ".rules"}) {
            if (fs::path p = project.parent_path() / (from_stem + fixed); fs::exists(p)) sidecars.push_back(p);
        }
    }
    if (g_template_mutant_copy_folder) {
        std::error_code ec;
        for (const fs::directory_entry& e : fs::directory_iterator(project.parent_path(), ec)) {
            if (e.is_regular_file() && e.path() != project) sidecars.push_back(e.path());
        }
    }
    bool ok = true;
    for (const fs::path& from : sidecars) {
        if (is_publish_file(project, from)) continue;   // to players, a map made from a template is another map
        if (!echo::path_utf8(from.filename()).starts_with(from_stem)) {
            std::error_code ec;
            fs::copy(from, to_project.parent_path() / from.filename(), fs::copy_options::overwrite_existing, ec);
            continue;
        }
        const std::string tail = echo::path_utf8(from.filename()).substr(from_stem.size());
        const fs::path    to = to_project.parent_path() / path_from_utf8(to_stem + tail);
        // A store may still be arriving from a Save As: copy what it will hold, never the carry's marker or temp files.
        if (from.filename() == mated::store_folder(project).filename() && !g_template_mutant_copy_store_raw) {
            ok = mated::copy_store(from, to) && ok;
            continue;
        }
        std::error_code ec;
        fs::copy(from, to, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
        ok = ok && !ec;
    }
    return ok;
}

}  // namespace

fs::path user_templates_dir() {
    if (g_templates_root) return *g_templates_root;
    const fs::path appdata = env_folder(L"APPDATA");
    return app_data_place("templates", appdata.empty() ? fs::path() : appdata / "EchoConstruct" / "templates");
}

fs::path new_maps_dir() {
    if (g_maps_root) return *g_maps_root;
    std::error_code ec;
    if (fs::is_directory(g_maps_home, ec)) return g_maps_home;   // an unplugged drive falls back to the usual place
    return usual_maps_dir();
}

fs::path documents_dir() {
    PWSTR    found = nullptr;
    fs::path folder;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Documents, KF_FLAG_DONT_VERIFY, nullptr, &found))) folder = found;
    ::CoTaskMemFree(found);
    return app_data_place({}, folder);
}

std::vector<fs::path> maps_folders() {
    std::vector<fs::path> folders{new_maps_dir()};
    const fs::path        profile = env_folder(L"USERPROFILE");
    const auto            add = [&](const fs::path& folder) {
        std::error_code ec;
        const bool      known = std::ranges::any_of(folders, [&](const fs::path& f) { return f == folder || fs::equivalent(f, folder, ec); });
        if (!folder.empty() && !known) folders.push_back(folder);
    };
    if (g_maps_root) return folders;
    add(usual_maps_dir());
    add(app_data_place("Maps", profile.empty() ? fs::path() : profile / "Documents" / "EchoConstruct" / "Maps"));
    return folders;
}

void            set_maps_home(fs::path folder) { g_maps_home = std::move(folder); }
const fs::path& maps_home() { return g_maps_home; }

bool in_own_folder(const fs::path& project) { return project.has_stem() && project.parent_path().filename() == project.stem(); }

fs::path own_folder_file(const fs::path& picked) {
    std::error_code ec;
    if (picked.empty() || fs::exists(picked, ec) || in_own_folder(picked)) return picked;
    fs::path dir = picked.parent_path();
    if (dir.has_filename() && fs::exists(dir / (dir.filename() += kProjectExtension), ec)) dir = dir.parent_path();   // inside another map's folder
    const std::string stem = echo::path_utf8(picked.stem());
    std::string       name = stem;
    // A map in the folder is seen whatever the case of its ending, so the file returned here never is one that exists.
    for (int n = 2; !is_free(dir / path_from_utf8(name)); ++n) name = stem + "_" + std::to_string(n);
    return dir / path_from_utf8(name) / path_from_utf8(name + std::string(kProjectExtension));
}

void set_user_template_roots_for_tests(fs::path templates, fs::path maps) {
    g_templates_root = std::move(templates);
    g_maps_root = std::move(maps);
}

std::vector<fs::path> project_sidecars(const fs::path& project) {
    std::vector<fs::path> out;
    const std::string     prefix = echo::path_utf8(project.stem()) + ".", full = echo::path_utf8(project.filename());
    const fs::path        autosave = persist::autosave_path_for(project);
    const fs::path        bake = fs::path(project.filename()) += ".bake";
    std::error_code       ec;
    for (const fs::directory_entry& e : fs::directory_iterator(project.parent_path(), ec)) {
        const fs::path& p = e.path();
        const std::string name = echo::path_utf8(p.filename());
        if (!name.starts_with(prefix) || p.filename() == project.filename() || p.filename() == autosave.filename()) continue;
        if (name.starts_with(full + ".saving") || (!name.starts_with(full + ".") && name.find(".emk2") != std::string::npos)) continue;   // a save's own, and "arena.v2.emk2" beside "arena.emk2"
        if (p.filename() == bake && !g_template_mutant_copy_bake) continue;
        out.push_back(p);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<UserTemplate> user_templates() {
    std::vector<UserTemplate> out;
    std::error_code           ec;
    for (const fs::directory_entry& e : fs::directory_iterator(user_templates_dir(), ec)) {
        if (!e.is_directory()) continue;
        UserTemplate   t;
        t.name = echo::path_utf8(e.path().filename());
        t.folder = e.path();
        const fs::path project = t.folder / path_from_utf8(t.name + std::string(kProjectExtension));
        std::error_code missing;
        t.saved = fs::last_write_time(project, missing);
        if (missing) continue;
        std::ifstream facts(t.folder / kTemplateFacts, std::ios::binary);
        for (std::string line; std::getline(facts, line);) {
            if (line.starts_with("level\t")) t.level_name = line.substr(6);
        }
        if (!t.level_name.empty() && t.level_name.back() == '\r') t.level_name.pop_back();
        out.push_back(std::move(t));
    }
    std::sort(out.begin(), out.end(), [](const UserTemplate& a, const UserTemplate& b) { return a.saved > b.saved; });
    return out;
}

Status save_as_template(EditorController& c, std::string_view wanted) {
    const EditorSession& session = c.session();
    if (!session.is_open()) return refused("TEMPLATE.SAVE.NO_MAP", "Open a map to save it as a template.");
    TemplateWrite write{std::string(wanted), session.map_name(), session.project_path(), session.dirty(), {}};
    write.write_project = [&session](const fs::path& target) {
        // The map as it is on screen, with a fresh history: a template starts new maps, not their undo steps.
        std::optional<EditorSession::AutosaveSnapshot> snap = session.autosave_snapshot(target, true);
        if (snap && snap->doc.export_name.empty()) snap->doc.export_name = session.export_map_name();   // what its scripts are attached under
        return snap ? persist::save(snap->doc, snap->settings, {}, snap->carried, snap->graphs, target, snap->level_script_host, snap->lighting,
                                    {}, snap->minted_events)
                    : refused("TEMPLATE.SAVE.NOTHING", "The map has nothing to save yet.");
    };
    return write_user_template(write);
}

Status write_user_template(const TemplateWrite& write) {
    const fs::path root = user_templates_dir();
    if (root.empty()) return refused("SETUP.DIR_WRITE", "The editor has no folder for templates, because APPDATA is not set.");
    std::string name = file_name_of(write.wanted_name);
    if (name.empty()) name = file_name_of(write.map_name);
    if (name.empty()) name = "My template";
    name = free_name(root, name);

    const fs::path  folder = root / path_from_utf8(name);
    const fs::path  target = folder / path_from_utf8(name + std::string(kProjectExtension));
    std::error_code ec;
    fs::create_directories(folder, ec);
    if (ec) return dir_write(root);

    Status        saved = write.write_project(target);
    std::ofstream facts(folder / kTemplateFacts, std::ios::binary);
    facts << "level\t" << write.map_name << '\n';
    if (saved.ok() && !facts) saved = dir_write(folder);
    facts.close();
    if (!saved.ok()) {
        fs::remove(target, ec);
        fs::remove(folder / kTemplateFacts, ec);
        fs::remove(folder, ec);   // only when empty: nothing else is ever deleted
        return saved;
    }

    if (write.project.empty()) {
        saved.add({Severity::Info, "TEMPLATE.SAVE.UNSAVED_MAP",
                   "Favourites and bake times are not included because this map has never been saved.", name, {}});
    } else if (!copy_sidecars(write.project, target)) {
        saved.add({Severity::Warning, "TEMPLATE.SAVE.SIDECARS",
                   "Some files saved beside " + echo::path_utf8(write.project.filename()) + " could not be copied into the template.", name, {}});
    }
    if (write.dirty) {
        saved.add({Severity::Info, "TEMPLATE.SAVE.DIRTY", "The template holds the map as it is on screen, unsaved changes included.", name, {}});
    }
    saved.add({Severity::Info, "TEMPLATE.SAVED", "Saved \"" + name + "\" as a template. Home lists it under My templates.", name, {}});
    return saved;
}

Result<fs::path> new_from_template(const UserTemplate& t, std::string_view new_map_name) {
    const fs::path project = t.folder / path_from_utf8(t.name + std::string(kProjectExtension));
    std::error_code ec;
    if (!fs::is_regular_file(project, ec)) {
        return Result<fs::path>(std::vector<Diagnostic>{{Severity::Blocking, "TEMPLATE.USER.MISSING",
                                                         "The template \"" + t.name + "\" is no longer in " + echo::path_utf8(t.folder) + ".", t.name, {}}});
    }
    const fs::path root = new_maps_dir();
    std::string    name = file_name_of(new_map_name);
    if (name.empty()) name = t.name;
    if (root.empty()) return failed_with(refused("SETUP.DIR_WRITE", "The editor has no folder for new maps, because Windows names no Documents folder."));
    const std::string typed = name;
    name = free_name(root, name);
    const fs::path folder = root / path_from_utf8(name);
    const fs::path copy = folder / path_from_utf8((g_template_mutant_file_keeps_typed_name ? typed : name) + std::string(kProjectExtension));
    fs::create_directories(folder, ec);
    if (!ec) fs::copy_file(project, copy, ec);
    if (ec || !copy_sidecars(project, copy) || !carry_publish_info({}, copy).diagnostics().empty()) return failed_with(dir_write(folder));
    if (is_earlier_project(project)) note_earlier_projects({&copy, 1});
    return copy;
}

Status begin_map_from_template(EditorController& c, std::string_view new_map_name) {
    if (!c.session().is_open()) return {};
    Status renamed = gamemode::rename_map(c, std::string(new_map_name));
    if (renamed.ok() && !g_template_mutant_keep_history) c.start_history_here();
    return renamed;
}

}  // namespace echo::ui

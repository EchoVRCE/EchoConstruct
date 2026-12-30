#include <ui/project_sidecars.hpp>

#include <algorithm>
#include <system_error>
#include <vector>

#include <echo/foundation/primitives.hpp>
#include <echo/persistence/level_data.hpp>
#include <echo/persistence/project.hpp>
#include <ui/controller.hpp>
#include <ui/project_parts.hpp>
#include <ui/publish_info.hpp>
#include <ui/user_templates.hpp>

#include "material_sidecar.hpp"

namespace echo::ui {
namespace fs = std::filesystem;

namespace {

detail::SidecarMutant g_mutant = detail::SidecarMutant::None;

void warn(Status& status, const char* code, std::string text) {
    status.add({Severity::Warning, code, std::move(text), {}, {}});
}

void write_session_part(const fs::path& path, const SessionSidecars& s, Status& status) {
    if (!s.mode && g_mutant == detail::SidecarMutant::ModeKeptRemoves) {
        std::error_code ec;
        fs::remove(session_sidecar_path(path, ".mode"), ec);
    } else if (!s.mode) {
        const fs::path  kept = session_sidecar_path(path, ".mode");
        std::error_code ec;
        if (!s.mode_kept_from.empty() && s.mode_kept_from != kept) fs::copy_file(s.mode_kept_from, kept, fs::copy_options::overwrite_existing, ec);
        warn(status, "PROJ.MODE.KEPT", "The game mode file was left as it is: it did not load (" + s.mode_kept_why + ").");
    } else if (!write_mode_sidecar(path, *s.mode)) {
        warn(status, "PROJ.MODE.WRITE", "The game mode could not be written beside the project.");
    }
    if (!write_rules_sidecar(path, s.rule_edits)) {
        warn(status, "UI.SAVE.RULES",
             "The project saved, but its game mode could not be written to " + echo::path_utf8(session_sidecar_path(path, ".rules"))
                 + ". Check that the folder is writable.");
    }
    if (!write_file_edits(session_sidecar_path(path, ".files"), s.file_edits)) {
        warn(status, "UI.SAVE.FILES",
             "The project saved, but its edited files could not be written to " + echo::path_utf8(session_sidecar_path(path, ".files"))
                 + ". Check that the folder is writable.");
    }
    if (!write_custom_sounds(path, s.custom_sounds)) {
        warn(status, "UI.SAVE.SOUNDS",
             "The project saved, but its list of imported sounds could not be written to " + echo::path_utf8(custom_sounds_path(path))
                 + ". Check that the folder is writable.");
    }
}

// The parts a save writes from the open map, plus the paths it makes itself: never copied from another project.
std::vector<fs::path> uncarried_names(const fs::path& project) {
    std::vector<fs::path> names;
    for (const ProjectPart& part : project_parts()) {
        const bool own = part.with_save || part.name == ".level_data" || part.name == ".writing" || (part.name == ".bake" && g_mutant != detail::SidecarMutant::CarryBake);
        if (part.place == PartPlace::Beside && own) names.push_back(project.filename() += part.name);
    }
    return names;
}

void carry_sidecars(const fs::path& project, const fs::path& from, Status& status) {
    const std::string           from_name = echo::path_utf8(from.filename());
    const std::string           own_prefix = from_name + ".";
    const std::string           to_name = echo::path_utf8(project.filename());
    const std::vector<fs::path> skipped = uncarried_names(from);
    const fs::path              from_store = mated::store_folder(from);
    std::error_code             ec;
    for (const fs::path& source : project_sidecars(from)) {
        const std::string name = echo::path_utf8(source.filename());
        // The stem rule also matches a separate project ("map.v2.ecproj"): only this project's own sidecars move.
        const bool own = name.starts_with(own_prefix);
        if (!own && g_mutant != detail::SidecarMutant::CarryWholeStem) continue;
        if (std::ranges::find(skipped, source.filename()) != skipped.end()) continue;
        if (is_publish_file(from, source)) continue;   // carry_publish_info copies these
        const fs::path target = project.parent_path() / (own ? path_from_utf8(to_name + name.substr(from_name.size())) : source.filename());
        std::string    why;
        fs::remove_all(target, ec);
        if (ec) {
            why = ec.message();
        } else if (source.filename() == from_store.filename()) {
            // A store may still be arriving from a Save As: copy_store copies what it will hold, never the carry's files.
            if (!mated::copy_store(source, target)) why = "a file in it could not be copied";
        } else {
            fs::copy(source, target, fs::copy_options::recursive, ec);
            if (ec) why = ec.message();
        }
        if (!why.empty()) {
            warn(status, "UI.SAVE.CARRY",
                 "The copy saved, but " + echo::path_utf8(source) + " could not be copied beside it: " + why
                     + ". Made materials or library entries stored there are missing from the copy.");
        }
    }
    if (!fs::exists(from_store, ec)) fs::remove_all(mated::store_folder(project), ec);
}

void write_editor_part(const fs::path& path, const EditorSidecars& e, Status& status) {
    if (!write_material_ledger(path, e.ledger)) {
        warn(status, "UI.SAVE.LEDGER",
             "The project saved, but its list of custom materials could not be written to " + echo::path_utf8(material_ledger_path(path))
                 + ", so a Blender round trip cannot find a custom material deleted from it.");
    }
    if (!write_import_sources(path, e.import_sources)) {
        warn(status, "UI.SAVE.IMPORTS",
             "The project saved, but where its imported models came from could not be written to "
                 + echo::path_utf8(import_sources_path(path)) + ", so they cannot be re-imported after it reopens.");
    }
    if (!write_texture_sources(path, e.texture_sources)) {
        warn(status, "UI.SAVE.TEXTURES",
             "The project saved, but where its imported textures came from could not be written to "
                 + echo::path_utf8(texture_sources_path(path)) + ", so they cannot be reloaded after it reopens.");
    }
    if (e.materials != nullptr && !mated::write_sidecar(*e.materials, path, e.store_owner.empty() ? path : e.store_owner)) {
        warn(status, "UI.SAVE.MATERIALS",
             "The project saved, but its material layers could not be written to " + echo::path_utf8(mated::sidecar_path(path))
                 + ", so made maps reopen as plain images.");
    }
    if (!write_project_labels(path, e.labels)) {
        warn(status, "UI.SAVE.LABELS",
             "The project saved, but the renamed objects' names could not be written to " + echo::path_utf8(project_labels_path(path))
                 + ". Check that the folder is writable.");
    }
    if (e.agent_keys && !write_project_agent_keys(path, *e.agent_keys)) {
        warn(status, "UI.SAVE.AGENTKEYS",
             "The project saved, but its agent keys could not be written to " + echo::path_utf8(project_agent_keys_path(path))
                 + ", so an agent re-applying a layout after it reopens will create its objects again.");
    }
}

}  // namespace

void detail::set_sidecar_mutant(SidecarMutant m) noexcept { g_mutant = m; }

// Defined here, not in controller.cpp: that object sits at the section limit without /bigobj.
EditorSidecars EditorController::save_sidecars(const model::Document& saved) const {
    EditorSidecars out;
    out.ledger = updated_ledger(material_ledger_, saved);
    out.import_sources = import_sources_;
    out.texture_sources = saved_texture_sources();
    out.materials = this;
    out.labels = labels_;
    out.agent_keys = agent_keys_text(*this);
    return out;
}

Status write_project_sidecars(const fs::path& project, const SessionSidecars* session, const EditorSidecars* editor,
                              const fs::path* carry_from) {
    Status status;
    if (session != nullptr) write_session_part(project, *session, status);
    // One file under two spellings (Arena, arena) has nothing to carry, and carrying would delete its own parts.
    std::error_code ec;
    const bool      same = carry_from != nullptr && (*carry_from == project || fs::equivalent(*carry_from, project, ec));
    // Before the material layers, which still land the untitled store's sources into the carried store.
    if (carry_from != nullptr && !carry_from->empty() && !same && g_mutant != detail::SidecarMutant::NoCarryFrom)
        carry_sidecars(project, *carry_from, status);
    if (editor != nullptr) write_editor_part(project, *editor, status);
    return status;
}

Status parts_not_saved(const Status& written) {
    static constexpr std::pair<std::string_view, std::string_view> kParts[] = {
        {"PROJ.MODE.WRITE", "its game mode"},           {"UI.SAVE.RULES", "its rules"},
        {"UI.SAVE.FILES", "its edited game files"},     {"UI.SAVE.SOUNDS", "its list of sounds"},
        {"UI.SAVE.LEDGER", "its list of materials"},    {"UI.SAVE.IMPORTS", "where its models came from"},
        {"UI.SAVE.TEXTURES", "where its pictures came from"}, {"UI.SAVE.MATERIALS", "the layers of its materials"},
        {"UI.SAVE.LABELS", "the names of its objects"}, {"UI.SAVE.AGENTKEYS", "the assistant's notes on it"},
    };
    Status      out;
    std::string missing;
    for (const Diagnostic& d : written.diagnostics()) {
        const auto part = std::ranges::find(kParts, std::string_view(d.code), &std::pair<std::string_view, std::string_view>::first);
        if (part == std::end(kParts)) out.add(d);
        else missing += (missing.empty() ? "" : ", ") + std::string(part->second);
    }
    if (!missing.empty())
        out.add({Severity::Blocking, "UI.SAVE.PARTS",
                 "The map is not saved: " + missing + " could not be written. The drive may be full. Make room, or use File, Save as and pick another place.", {}, {}});
    return out;
}

Status carry_other_files(const fs::path& project, const fs::path& from) {
    Status                      status;
    const std::string           own_prefix = echo::path_utf8(from.filename()) + ".";
    const std::string           autosave = echo::path_utf8(persist::autosave_path_for(from).filename());
    const std::vector<fs::path> skipped = uncarried_names(from);
    for (const fs::path& source : project_sidecars(from)) {
        const std::string name = echo::path_utf8(source.filename());
        if (!name.starts_with(own_prefix) || name.starts_with(autosave) || is_publish_file(from, source)) continue;
        if (std::ranges::find(skipped, source.filename()) != skipped.end() || source.filename() == mated::store_folder(from).filename()) continue;
        fs::path target = project;
        target += path_from_utf8(name.substr(own_prefix.size() - 1));
        std::error_code ec;
        fs::copy(source, target, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
        if (ec) warn(status, "UI.SAVE.CARRY", "The map saved, but " + echo::path_utf8(source) + " could not be copied to it: " + ec.message());
    }
    return status;
}

}  // namespace echo::ui

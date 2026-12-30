// W4-SHARE for the assistant: version.save, version.restore and the version.list read; share.export, share.import,
// kit.save_selection and model.remove. Each runs the same ui:: function as its button, so both paths write the same files.
#include <algorithm>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <echo/persistence/versions.hpp>
#include <ui/controller.hpp>
#include <ui/headset_export.hpp>
#include <ui/import_removal.hpp>
#include <ui/share_files.hpp>
#include <ui/share_zip.hpp>
#include <ui/v02_copy.hpp>
#include "json_util.hpp"
#include "op_registry.hpp"
#include "texture_files.hpp"

namespace echo::agent {
namespace {

std::string_view kind_key(persist::VersionKind kind) {
    switch (kind) {
        case persist::VersionKind::Manual: return "manual";
        case persist::VersionKind::Export: return "export";
        case persist::VersionKind::BeforeRestore: return "before_restore";
    }
    return "manual";
}

Json version_row(const persist::VersionInfo& v) {
    Json row = Json::object();
    row.set("file", Json(path_utf8(v.file.filename())));
    row.set("label", Json(v.label));
    row.set("kind", Json(kind_key(v.kind)));
    row.set("saved_utc", Json(v.saved_utc));
    row.set("bytes", Json(static_cast<double>(v.bytes)));
    row.set("note", Json(v.note));
    return row;
}

// version.list {}
Result<std::string> read_list(const ReadContext& rc, const Json&) {
    if (rc.shell == nullptr) return Result<std::string>(std::vector<Diagnostic>{agent_error("E_INTERNAL", "version.list: read on the main thread only")});
    if (const Status may = user_says_yes("version.list", "Let the assistant see the saved versions of this map, with their names and notes?", {}, false); !may.ok()) {
        return Result<std::string>(std::vector<Diagnostic>(may.diagnostics().begin(), may.diagnostics().end()));
    }
    const std::filesystem::path& project = rc.shell->session().project_path();
    Json rows = Json::array();
    for (const persist::VersionInfo& v : persist::list_versions(project)) rows.push(version_row(v));
    Json out = Json::object();
    out.set("versions", std::move(rows));
    out.set("bytes", Json(static_cast<double>(persist::versions_bytes(project))));
    const std::string why_not = ui::version_unavailable_reason(*rc.shell);
    if (!why_not.empty()) out.set("why_not", Json(why_not));
    return out.dump();
}

// version.save {label?}
Result<OpResult> run_save(OpContext& ctx, const Json& args) {
    if (!args["label"].is_null() && !args["label"].is_string()) return failed("E_ARGS", "version.save: `label` is plain text");
    const std::string label = args["label"].is_string() && !args["label"].as_string().empty() ? args["label"].as_string() : "Version";
    if (const std::string why_not = ui::version_unavailable_reason(ctx.shell); !why_not.empty()) return failed("E_UNAVAILABLE", "version.save: " + why_not);
    if (ctx.dry_run) return OpResult{};
    Result<ui::VersionCapture> capture = ui::capture_version(ctx.shell, label, persist::VersionKind::Manual);
    if (!capture.ok()) return failed_from(capture);
    Result<std::optional<persist::VersionInfo>> written = ui::write_version(capture.value());
    if (!written.ok()) return failed_from(written);
    OpResult result;
    if (written.value()) result.value_json = version_row(*written.value()).dump();
    return result;
}

Json string_rows(const std::vector<std::string>& lines) {
    Json a = Json::array();
    for (const std::string& line : lines) a.push(Json(line));
    return a;
}

// version.save_copy {for, folder, dry_run?, replace?}: the File menu's "Save a copy for EchoConstruct 0.2...".
Result<OpResult> run_save_copy(OpContext& ctx, const Json& args) {
    if (!args["for"].is_string() || args["for"].as_string() != "0.2") return failed("E_ARGS", "version.save_copy: `for` is \"0.2\"");
    if (!args["folder"].is_string() || args["folder"].as_string().empty()) return failed("E_ARGS", "version.save_copy: `folder` is the folder to write the copy into");
    for (const char* flag : {"dry_run", "replace"}) {
        if (!args[flag].is_null() && !args[flag].is_bool()) return failed("E_ARGS", std::string("version.save_copy: `") + flag + "` is true or false");
    }
    if (!ctx.shell.session().is_open()) return failed("E_UNAVAILABLE", "version.save_copy: open a map first");
    const Result<std::filesystem::path> folder = checked_write_path(args["folder"].as_string(), "folder");
    if (!folder.ok()) return failed_from(folder);
    const bool dry_run = ctx.dry_run || (args["dry_run"].is_bool() && args["dry_run"].as_bool());
    const bool replace = args["replace"].is_bool() && args["replace"].as_bool();
    ui::V02CopyReport report;
    Status status = ui::save_v02_copy(ctx.shell, folder.value(), dry_run, false, &report);
    if (replace && !status.ok() && status.diagnostics().front().code == "UI.V02COPY.EXISTS") {
        const std::filesystem::path name = ui::v02_copy_name(ctx.shell.session());
        if (const Status may = user_lets_overwrite(ctx, "version.save_copy", folder.value() / name); !may.ok()) return settle(may, OpResult{});
        status = ui::save_v02_copy(ctx.shell, folder.value(), false, true, &report);
    }
    if (!status.ok()) return settle(status, OpResult{});
    Json value = Json::object();
    value.set("left_out", string_rows(report.left_out));
    value.set("plain", string_rows(report.plain));
    value.set("parts", string_rows(report.parts));
    value.set("history_cut", Json(report.history_cut));
    OpResult result;
    result.value_json = value.dump();
    return settle(status, std::move(result));
}

// version.restore {file}
Result<OpResult> run_restore(OpContext& ctx, const Json& args) {
    if (!args["file"].is_string() || args["file"].as_string().empty()) return failed("E_ARGS", "version.restore: `file` is a version's file name from version.list");
    const std::filesystem::path& project = ctx.shell.session().project_path();
    const std::string file = args["file"].as_string();
    const auto listed = persist::list_versions(project);
    const auto chosen = std::ranges::find_if(listed, [&](const persist::VersionInfo& v) { return path_utf8(v.file.filename()) == file; });
    if (chosen == listed.end()) return failed("E_NOT_FOUND", "version.restore: no version named " + file + "; version.list names them");
    if (ctx.dry_run) return OpResult{};
    return settle(ui::restore_project_version(ctx.shell, chosen->file), OpResult{});
}

void add_notes(OpResult& result, std::span<const Diagnostic> notes) {
    for (const Diagnostic& d : notes) result.warnings.push_back(d.code + ": " + d.message);
}

std::filesystem::path share_path(const std::string& file) {
    std::filesystem::path path = path_from_utf8(file);
    if (path.extension() != ui::kShareExtension) path += std::filesystem::path(ui::kShareExtension);
    return path;
}

// share.export {kind:"kit"|"prefab", key, file, imports?, replace?}
Result<OpResult> run_share_export(OpContext& ctx, const Json& args) {
    const std::string kind = args["kind"].is_string() ? args["kind"].as_string() : "kit";
    if (kind != "kit" && kind != "prefab") return failed("E_ARGS", "share.export: `kind` is \"kit\" or \"prefab\"");
    if (!args["key"].is_string() || args["key"].as_string().empty()) return failed("E_ARGS", "share.export: `key` names the kit or prefab");
    if (!args["file"].is_string() || args["file"].as_string().empty()) return failed("E_ARGS", "share.export: `file` is the .eckit path to write");
    const std::filesystem::path file = share_path(args["file"].as_string());
    if (!file.is_absolute()) return failed("E_ARGS", "share.export: `file` is a full path");
    if (const auto local = checked_write_path(path_utf8(file), "file"); !local.ok()) return failed_from(local);
    if (const Status target = ui::share_file_target(file, args["replace"].as_bool(false)); !target.ok()) {
        const Diagnostic& d = target.diagnostics().front();
        return failed(d.code == "SHARE.FILE.EXISTS" ? "E_EXISTS" : "E_ARGS", "share.export: " + d.message);
    }
    std::vector<std::string> imports;
    const Json& listed = args["imports"];
    for (std::size_t i = 0; i < listed.size(); ++i) {
        if (!listed[i].is_string()) return failed("E_ARGS", "share.export: `imports` lists imported model names");
        imports.push_back(listed[i].as_string());
    }
    if (kind == "prefab" && !imports.empty()) return failed("E_ARGS", "share.export: a prefab file carries no model, so `imports` is for kits");
    if (ctx.dry_run) return OpResult{};
    if (const Status may = user_lets_overwrite(ctx, "share.export", file); !may.ok()) return settle(may, OpResult{});
    const std::string key = args["key"].as_string();
    Result<ui::ShareFile> written = kind == "prefab"
        ? ui::export_prefab_file(key, file)
        : ui::export_kit_file(ctx.shell, key, imports, ui::share_guard(ctx.shell), file);
    if (!written.ok()) return failed_from(written);
    Json out = Json::object();
    out.set("file", Json(path_utf8(file)));
    out.set("carried", Json(static_cast<double>(written.value().assets.size())));
    Json by_reference = Json::array();
    for (const std::string& name : written.value().by_reference) by_reference.push(Json(name));
    out.set("by_reference", std::move(by_reference));
    OpResult result;
    result.value_json = out.dump();
    return result;
}

// share.zip {map, quest?, file?, replace?}
Result<OpResult> run_share_zip(OpContext& ctx, const Json& args) {
    if (!args["map"].is_string() || args["map"].as_string().empty()) {
        return failed("E_ARGS", "share.zip: `map` is the exported map file (the export job's result names it)");
    }
    if (!args["quest"].is_null() && !args["quest"].is_string()) return failed("E_ARGS", "share.zip: `quest` is the exported content-<map>.zip");
    ui::ExportedMap             map{.quest_pack = path_from_utf8(args["quest"].is_string() ? args["quest"].as_string() : std::string())};
    const std::filesystem::path exported = path_from_utf8(args["map"].as_string());
    (exported.extension() == L".zip" ? map.quest_pack : map.pc) = exported;
    if (!exported.is_absolute() || (!map.quest_pack.empty() && !map.quest_pack.is_absolute())) {
        return failed("E_ARGS", "share.zip: `map` and `quest` are full paths");
    }
    for (const char* key : {"map", "quest"}) {
        if (!args[key].is_string() || args[key].as_string().empty()) continue;
        if (const auto local = checked_local_path(args[key].as_string(), key); !local.ok()) return failed_from(local);
    }
    if (!args["file"].is_null() && !args["file"].is_string()) return failed("E_ARGS", "share.zip: `file` is the .zip path to write");
    const std::filesystem::path file = args["file"].is_string() && !args["file"].as_string().empty() ? path_from_utf8(args["file"].as_string())
                                                                                                    : ui::player_zip_path(map);
    if (!file.is_absolute()) return failed("E_ARGS", "share.zip: `file` is a full path");
    if (const auto local = checked_write_path(path_utf8(file), "file"); !local.ok()) return failed_from(local);
    if (const Status target = ui::player_zip_target(file, args["replace"].as_bool(false)); !target.ok()) {
        const Diagnostic& d = target.diagnostics().front();
        return failed(d.code == "SHARE.ZIP.EXISTS" ? "E_EXISTS" : "E_ARGS", "share.zip: " + d.message);
    }
    if (ctx.dry_run) return OpResult{};
    if (const Status may = user_lets_overwrite(ctx, "share.zip", file); !may.ok()) return settle(may, OpResult{});
    const ui::EditorSession&       session = ctx.shell.session();
    if (!map.pc.empty()) map.beside = ui::levels_beside_map(session.settings(), ctx.shell.document(), path_utf8(map.pc.stem()));
    const Result<ui::PlayerZip>    written = ui::package_for_players(session.project_path(), map, file);
    if (!written.ok()) return failed_from(written);
    Json members = Json::array();
    for (const std::string& name : written.value().members) members.push(Json(name));
    Json out = Json::object();
    out.set("file", Json(path_utf8(written.value().file)));
    out.set("bytes", Json(static_cast<double>(written.value().bytes)));
    out.set("members", std::move(members));
    OpResult result;
    result.value_json = out.dump();
    return result;
}

// share.import {file}
Result<OpResult> run_share_import(OpContext& ctx, const Json& args) {
    if (!args["file"].is_string() || args["file"].as_string().empty()) return failed("E_ARGS", "share.import: `file` is the .eckit path to read");
    const std::filesystem::path file = path_from_utf8(args["file"].as_string());
    if (!file.is_absolute()) return failed("E_ARGS", "share.import: `file` is a full path");
    if (const auto local = checked_local_path(path_utf8(file), "file"); !local.ok()) return failed_from(local);
    if (ctx.dry_run) return OpResult{};
    Result<ui::ShareImported> imported = ui::import_share_file(ctx.shell, file);
    if (!imported.ok()) return failed_from(imported);
    const ui::ShareImported& done = imported.value();
    Json out = Json::object();
    if (done.kind == ui::ShareKind::Prefab) out.set("prefab", Json(done.prefab_key));
    else out.set("kit", Json(done.kit_key));
    Json names = Json::array();
    for (const std::string& name : done.imports) names.push(Json(name));
    out.set("imports", std::move(names));
    OpResult result;
    result.value_json = out.dump();
    add_notes(result, done.notes);
    return result;
}

// kit.save_selection {title, id|ids?}
Result<OpResult> run_save_kit(OpContext& ctx, const Json& args) {
    if (!args["title"].is_string() || args["title"].as_string().empty()) return failed("E_ARGS", "kit.save_selection: `title` names the kit");
    std::vector<ActorId> chosen;
    if (!targets_of(args).is_null()) {
        const Result<std::vector<std::string>> targets = resolve_targets(ctx, targets_of(args));
        if (!targets.ok()) return failed_from(targets);
        Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
        if (!live.ok()) return failed_from(live);
        chosen = std::move(live.value());
        if (chosen.empty()) return failed("E_ARGS", "kit.save_selection: `id` or `ids` named no object");
    } else if (ctx.shell.selection().actors().empty()) {
        return failed("E_ARGS", "kit.save_selection: nothing is selected; pass `id` or `ids`");
    }
    if (ctx.dry_run) return OpResult{};
    if (!chosen.empty()) ctx.shell.select(chosen, ui::SelectMode::Replace);
    Result<ui::SavedKit> saved = ui::save_selection_as_kit(ctx.shell, args["title"].as_string());
    if (!saved.ok()) return failed_from(saved);
    Json out = Json::object();
    out.set("kit", Json(saved.value().key));
    OpResult result;
    result.value_json = out.dump();
    add_notes(result, saved.value().notes);
    return result;
}

// model.remove {name}
Result<OpResult> run_model_remove(OpContext& ctx, const Json& args) {
    if (!args["name"].is_string() || args["name"].as_string().empty()) return failed("E_ARGS", "model.remove: `name` is an imported model's name");
    const std::string name = args["name"].as_string();
    if (const std::optional<std::string> in_use = ui::import_in_use_reason(ctx.shell, name)) return failed("E_IN_USE", "model.remove: " + *in_use);
    if (ctx.dry_run) return OpResult{};
    OpResult result;
    result.changed = {"imports"};
    return settle(ui::remove_import(ctx.shell, name), std::move(result));
}

const bool registered = [] {
    OpDef share_export;
    share_export.name      = "share.export";
    share_export.signature = "share.export {kind:\"kit\"|\"prefab\", key, file, imports?:[name], replace?}";
    share_export.summary   = "Writes a kit or prefab as a .eckit file to share (Library > Kits or Prefabs, Export file). Game objects go by key "
                             "and never as files; `imports` adds your own imported models to a kit, and one made from the game's files "
                             "is listed in by_reference instead of carried. An existing file is E_EXISTS unless replace is true.";
    share_export.examples  = {R"({"op":"share.export","kind":"kit","key":"my_door_set","file":"D:\\shared\\door_set.eckit"})"};
    share_export.undoable  = false;
    share_export.batchable = false;
    share_export.run       = run_share_export;
    register_op(std::move(share_export));

    OpDef share_import;
    share_import.name      = "share.import";
    share_import.signature = "share.import {file}";
    share_import.summary   = "Adds a .eckit kit or prefab file (Library > Open a kit or prefab file). A kit needs a saved project with "
                             "nothing unsaved: its models go beside the project and the project reopens; a taken name gets a number. Alone in its call.";
    share_import.examples  = {R"({"op":"share.import","file":"D:\\shared\\door_set.eckit"})"};
    share_import.undoable  = false;
    share_import.batchable = false;
    share_import.run       = run_share_import;
    register_op(std::move(share_import));

    OpDef share_zip;
    share_zip.name      = "share.zip";
    share_zip.signature = "share.zip {map, quest?, file?, replace?}";
    share_zip.summary   = "Packages an exported map for players (Export > A file to share): a .zip of the exported map file `map` (the PC .kfclvl or "
                          "the headset's content-<map>.zip; `quest` adds the latter to the former), INSTALL.txt and a CHANGELOG from the version notes; "
                          "`file` (a .zip) defaults to <map>_for_players.zip beside it. An existing file is E_EXISTS unless replace is true. "
                          "Refused before writing when a file isn't one that Export made, or holds a whole package of the game.";
    share_zip.examples  = {R"({"op":"share.zip","map":"D:\\maps\\my_arena.kfclvl"})"};
    share_zip.undoable  = false;
    share_zip.batchable = false;
    share_zip.run       = run_share_zip;
    register_op(std::move(share_zip));

    OpDef save_kit;
    save_kit.name      = "kit.save_selection";
    save_kit.signature = "kit.save_selection {title, id|ids?}";
    save_kit.summary   = "Keeps the selected objects (or `ids`, which become the selection) as a new kit on the Kits shelf "
                         "(Library > Kits, Save selection as kit). Only the stock level's own objects can be kept; others are named in warnings.";
    save_kit.examples  = {R"({"op":"kit.save_selection","title":"Door set","ids":["<handle>","<handle 2>"]})"};
    save_kit.undoable  = false;
    save_kit.batchable = false;
    save_kit.run       = run_save_kit;
    register_op(std::move(save_kit));

    OpDef model_remove;
    model_remove.name      = "model.remove";
    model_remove.signature = "model.remove {name}";
    model_remove.summary   = "Removes one imported model from the project (the Assets row's Remove); refused while an object or prefab uses it, "
                             "with what uses it. One undo step.";
    model_remove.examples  = {R"({"op":"model.remove","name":"crate"})"};
    model_remove.run       = run_model_remove;
    register_op(std::move(model_remove));

    OpDef save;
    save.name      = "version.save";
    save.signature = "version.save {label?}";
    save.summary   = "Keeps the project as it stands, unsaved edits included, as a version in <project folder>/.versions "
                     "(File > Versions). Needs a saved project. Not an undo step; the document is unchanged.";
    save.examples  = {R"({"op":"version.save","label":"before the door rework"})"};
    save.undoable  = false;
    save.batchable = false;
    save.run       = run_save;
    register_op(std::move(save));

    OpDef save_copy;
    save_copy.name      = "version.save_copy";
    save_copy.signature = "version.save_copy {for, folder, dry_run?, replace?}";
    save_copy.summary   = "Writes a copy of the project that EchoConstruct 0.2 opens (File > Save a copy for version 0.2), "
                          "leaving out what 0.2 cannot hold: objects, resources and mode parts not tested in game yet, and "
                          "the undo history that made them. `for` is \"0.2\". Returns left_out, plain, parts and history_cut; "
                          "dry_run returns them, or the refusal, without writing. An existing copy is replaced only with "
                          "\"replace\": true. The open project is unchanged; not an undo step.";
    save_copy.examples  = {R"({"op":"version.save_copy","for":"0.2","folder":"D:/for-0.2","dry_run":true})"};
    save_copy.undoable  = false;
    save_copy.batchable = false;
    save_copy.run       = run_save_copy;
    register_op(std::move(save_copy));

    OpDef restore;
    restore.name      = "version.restore";
    restore.signature = "version.restore {file}";
    restore.summary   = "Opens the version `file` (a file name from version.list) as the project. The work as it stands is "
                        "kept first as the version \"Before restore\"; the restored project reads unsaved until a Save. Alone in its call.";
    restore.examples  = {R"({"op":"version.restore","file":"20261112-210409-before-the-door-rework.ecproj"})"};
    restore.undoable  = false;
    restore.batchable = false;
    restore.run       = run_restore;
    register_op(std::move(restore));

    ReadKindDef list;
    list.kind        = "version.list";
    list.signature   = "version.list {}";
    list.summary     = "The project's versions, newest first: file, label, kind (manual, export, before_restore), UTC time, "
                       "bytes and note, with the space all versions use; why_not when versions are unavailable (an unsaved project). The user is asked first.";
    list.examples    = {R"({"k":"version.list"})"};
    list.main_thread = true;
    list.run         = read_list;
    register_read_kind(std::move(list));
    return true;
}();

}  // namespace
}  // namespace echo::agent

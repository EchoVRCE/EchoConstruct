// §4.7: install, update, repair and the plugin-only update as one journaled sequence (S1-S7), plus the update hold.
#include "local_internal.hpp"

namespace echo::nevr {

namespace fs = std::filesystem;
using namespace detail;

namespace detail {

Status apply_config(Journal* journal, const std::string& step, const fs::path& nevr_root, fs::path backup_dir, const ConfigEdit& edit) {
    const fs::path config = nevr_root / L"config.yaml";
    const bool existed = file_exists(config);
    std::string before;
    if (existed) {
        Result<std::string> text = read_text(config);
        if (!text.has_value()) return Status(std::vector<Diagnostic>(text.diagnostics().begin(), text.diagnostics().end()));
        before = std::move(text.value());
    }
    Result<std::string> after = edit(before);
    if (!after.has_value()) return Status(std::vector<Diagnostic>(after.diagnostics().begin(), after.diagnostics().end()));
    if (after.value() == before) return {};
    if (Status valid = validate_block_merge(before, after.value()); !valid.ok()) return valid;

    if (backup_dir.empty()) backup_dir = create_backup_dir(loader_root(nevr_root));
    if (backup_dir.empty()) return refused("BACKUP", "could not create a backup folder", path_utf8(loader_root(nevr_root)));
    fs::path prior;
    if (existed) {
        prior = backup_dir / L"config.yaml";
        if (Status copied = copy_verified(config, prior, sha256_bytes(before)); !copied.ok()) return copied;
    }
    std::optional<std::size_t> row;
    if (journal) {
        Result<std::size_t> added = journal->add({step, "config", prior, config, sha256_bytes(after.value()), "pending"});
        if (!added.has_value()) return Status(std::vector<Diagnostic>(added.diagnostics().begin(), added.diagnostics().end()));
        row = added.value();
    }
    Status written = write_file_atomic(config, after.value());
    if (row) journal->set_result(*row, written.ok() ? "ok" : "error: " + first_message(written));
    return written;
}

}  // namespace detail

namespace {

constexpr std::string_view kProfileMismatch =
    "nevr was installed for a different Windows account (the one that approved the UAC prompt); sign in as an administrator "
    "and run EchoConstruct there, or ask that account's owner";

Status with_note(Status status, std::string note) {
    status.add(Diagnostic{Severity::Info, "NEVR.NOTE", std::move(note), {}, {}});
    return status;
}

template <class T> Status as_status(const Result<T>& r) {
    return Status(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end()));
}

fs::path plugin_target(const fs::path& nevr_root) {
    return nevr_root / std::wstring(nevr_layout::kPluginsDir) / std::wstring(kPluginFile);
}

Status preconditions(InstallAction action, const VerifiedPackage& pkg, const fs::path& bin_dir, const fs::path& nevr_root,
                     const fs::path& bundled_plugin, const LocalSeams& seams) {
    if (nevr_root.empty()) return refused("ROOT", "the nevr root is unknown (LOCALAPPDATA is not set)");
    if (seams.process_running(kGameExe)) return refused("GAME_RUNNING", "Echo VR is running; close it first", "echovr.exe");
    if (!file_exists(bundled_plugin)) return refused("PLUGIN_MISSING", "the bundled map loader plugin is missing", path_utf8(bundled_plugin));
    if (action != InstallAction::PluginOnly) {
        if (bin_dir.empty() || !fs::is_directory(bin_dir)) return refused("BIN", "the game folder was not found", path_utf8(bin_dir));
        if (pkg.version.empty() || pkg.installer_exe.empty() || !file_exists(pkg.installer_exe)) {
            return refused("NO_PACKAGE", "no verified nevr-runtime package is available (offline or unverified); nothing was changed",
                           path_utf8(pkg.installer_exe));
        }
    }
    if (const Result<std::string> yaml = read_text(nevr_root / L"config.yaml"); yaml.has_value()) {
        const ConfigState config = inspect_config(yaml.value());
        if (config.plugin_block == ConfigBlockState::Unmergeable || config.plugin_block == ConfigBlockState::ForeignEntry) {
            return refused("CONFIG", "config.yaml cannot be merged: " + config.detail, "config.yaml");
        }
    }
    return {};
}

std::vector<std::wstring> install_args(const VerifiedPackage& pkg, const fs::path& bin_dir, const NevrInstallState& state) {
    std::vector<std::wstring> args = {L"pc", L"install", L"--dir", bin_dir.native(), L"--package-dir", pkg.dir.native(),
                                      L"--version", utf16_from_utf8(pkg.version)};
    const std::string installed = !state.record.release.empty() ? state.record.release : state.runtime.product_version;
    if (!installed.empty() && compare_versions(installed, pkg.version) > 0) args.push_back(L"--allow-downgrade");
    return args;
}

fs::path record_backup_path(const std::string& backup, const fs::path& nevr_root, const fs::path& bin_dir) {
    if (backup.empty()) return {};
    const fs::path p = path_from_utf8(backup);
    if (p.is_absolute()) return p;
    if (file_exists(nevr_root / p)) return nevr_root / p;
    return bin_dir / p;
}

std::string verify_installed(const NevrInstallState& after, const VerifiedPackage& pkg, const NevrInstallState& before,
                             const std::string& s1_sha, const fs::path& bin_dir, const fs::path& nevr_root) {
    if (after.status != NevrStatus::Installed) return "nevr is not installed after the installer ran";
    if (after.record.release != pkg.version) return "the install record names " + after.record.release + ", not " + pkg.version;
    if (after.host.sha256 != after.record.installed_sha256) return "the host BugSplat64.dll is not the one the record names";
    if (!after.runtime.present) return "nevr-runtime.dll is missing";
    const bool over_stock_host = before.host.present && before.host.product_name != kNevrProductName;
    if (over_stock_host) {
        const fs::path backup = record_backup_path(after.record.backup, nevr_root, bin_dir);
        if (backup.empty() || !file_exists(backup)) return "nevr's backup of the stock BugSplat64.dll is missing";
        if (sha256_or_empty(backup) != s1_sha) return "nevr's backup of BugSplat64.dll is not the stock file";
    }
    return {};
}

void take_undo(InstallOutcome& out, UndoReport undo) {
    out.rollback = undo.result;
    for (std::string& step : undo.manual_steps) out.manual_steps.push_back(std::move(step));
}

}  // namespace

InstallPlan plan_install(InstallAction action, const VerifiedPackage& pkg, const NevrInstallState& state, const MapMigrationChoice& choice,
                         const fs::path& bin_dir, const fs::path& nevr_root, const LocalSeams& seams_in) {
    const LocalSeams seams = with_defaults(seams_in);
    InstallPlan plan;
    if (seams.process_running(kGameExe)) plan.refusal = refused("GAME_RUNNING", "Echo VR is running; close it first", "echovr.exe");
    if (state.config.plugin_block == ConfigBlockState::Unmergeable || state.config.plugin_block == ConfigBlockState::ForeignEntry) {
        plan.refusal = refused("CONFIG", "config.yaml cannot be merged: " + state.config.detail, "config.yaml");
    }
    const fs::path backup = loader_root(nevr_root) / std::wstring(nevr_layout::kBackupDir);
    const auto add = [&](PlanKind kind, std::string text, fs::path from = {}, fs::path to = {}, bool elevated = false) {
        plan.items.push_back({kind, std::move(text), std::move(from), std::move(to), elevated});
    };
    add(PlanKind::Backup, "Everything below is journaled in a new folder under " + path_utf8(backup) + ", so it can be rolled back.", {}, backup);
    if (state.legacy.content_root_present) {
        add(PlanKind::Move,
            "Move EchoConstruct's folder out of nevr's content folder: nevr reads every folder there as a content pack and refuses them all "
            "while it is there. Maps, logs and backups keep their names (a map that differs from one already moved is kept in the backup "
            "folder); the cache is rebuilt. This move is not rolled back.",
            content_echomaps_root(nevr_root), loader_root(nevr_root));
    }

    if (action != InstallAction::PluginOnly) {
        if (pkg.installer_exe.empty() || !file_exists(pkg.installer_exe)) {
            plan.refusal = refused("NO_PACKAGE", "no verified nevr-runtime package is available (offline or unverified)");
        }
        add(PlanKind::Note, "nevr-runtime " + pkg.version + " from the verified package (zip sha256 " + pkg.zip_sha256 + ").", pkg.dir);
        if (state.host.present) add(PlanKind::Backup, "Back up the game's BugSplat64.dll.", bin_dir / std::wstring(kHostDll), backup);
    }
    const fs::path plugin = plugin_target(nevr_root);
    if (!state.plugin_current) {
        if (state.plugin.present) add(PlanKind::Backup, "Back up the older map loader plugin.", plugin, backup);
        add(PlanKind::Copy, "Place EchoConstruct's map loader plugin in nevr's plugins folder.", {}, plugin);
    }
    if (state.config.plugin_block != ConfigBlockState::Current) {
        add(PlanKind::ConfigEdit, "Add the marked EchoMapLoader block to config.yaml (the rest of the file is kept byte for byte).", {},
            nevr_root / L"config.yaml");
    }
    if (action == InstallAction::PluginOnly) return plan;

    const bool writable = seams.dir_writable(bin_dir);
    plan.needs_elevation = !writable;
    const bool legacy_step = action == InstallAction::Install || state.legacy.dbgcore.present;
    if (legacy_step && writable) {
        for (const fs::path& f : legacy_files(bin_dir)) {
            add(PlanKind::Move, "Move the old loader file into the backup folder.", f, backup / L"<new>" / L"game" / f.lexically_relative(bin_dir));
        }
    } else if (legacy_step && state.legacy.dbgcore.present) {
        add(PlanKind::Note, "The game folder is not writable: nevr's installer moves dbgcore.dll aside itself, with its own backup.",
            bin_dir / L"dbgcore.dll");
    }
    add(PlanKind::RunInstaller, std::string("Run nevr's installer") + (writable ? "." : " as administrator (the game folder needs it)."),
        pkg.installer_exe, bin_dir, !writable);

    if (action == InstallAction::Install && choice.mode != MapMigrationChoice::Mode::Leave) {
        const bool move = choice.mode == MapMigrationChoice::Mode::Move && writable;
        std::error_code ec;
        for (fs::directory_iterator it(bin_dir / L"maps", ec), end; !ec && it != end; it.increment(ec)) {
            if (!it->is_regular_file(ec) || it->path().extension() != L".kfclvl") continue;
            add(move ? PlanKind::Move : PlanKind::Copy, std::string(move ? "Move" : "Copy") + " the map into nevr's maps folder.", it->path(),
                loader_root(nevr_root) / L"maps" / it->path().filename());
        }
    }
    if (action == InstallAction::Install && choice.clean_old_root && state.legacy.old_root_present) {
        const fs::path old_root = old_echomaps_root(nevr_root);
        add(PlanKind::Delete, "Delete the old loader cache (it is rebuilt when needed).", old_root / L"cache");
        add(PlanKind::Move, "Move the old loader logs into the backup folder.", old_root, backup);
    }
    if (!pkg.installer_exe.empty() && file_exists(pkg.installer_exe)) {
        const Result<RunResult> nevr_plan = seams.run_installer(
            pkg.installer_exe,
            {L"pc", L"plan", L"--dir", bin_dir.native(), L"--package-dir", pkg.dir.native(), L"--version", utf16_from_utf8(pkg.version)}, false);
        if (nevr_plan.has_value()) {
            plan.nevr_plan_json = nevr_plan.value().stdout_json;
        } else {
            add(PlanKind::Note, "nevr's own plan could not be shown: " + first_message(nevr_plan));
        }
    }
    return plan;
}

InstallOutcome run_install(InstallAction action, const VerifiedPackage& pkg, const MapMigrationChoice& choice, const fs::path& bin_dir,
                           const fs::path& nevr_root, const fs::path& bundled_plugin, const LocalSeams& seams_in) {
    const LocalSeams seams = with_defaults(seams_in);
    InstallOutcome out;
    out.status = preconditions(action, pkg, bin_dir, nevr_root, bundled_plugin, seams);
    if (!out.status.ok()) return out;

    const NevrInstallState before = detect_nevr(bin_dir, nevr_root, bundled_plugin);
    const std::string installer_sha = action == InstallAction::PluginOnly ? std::string() : sha256_or_empty(pkg.installer_exe);
    const fs::path lroot = loader_root(nevr_root);
    const fs::path backup = create_backup_dir(lroot);
    if (backup.empty()) {
        out.status = refused("BACKUP", "could not create a backup folder", path_utf8(lroot));
        return out;
    }
    Result<Journal> created = Journal::create(backup, {bin_dir, nevr_root, pkg.dir, pkg.installer_exe, pkg.version});
    if (!created.has_value()) {
        out.status = as_status(created);
        return out;
    }
    Journal& journal = created.value();
    out.journal = journal.file();
    const auto fail = [&](Status status, const std::set<std::string>& undo_steps) {
        out.status = std::move(status);
        if (!undo_steps.empty()) take_undo(out, undo_rows(journal, undo_steps, false, seams, nullptr));
        out.after = detect_nevr(bin_dir, nevr_root, bundled_plugin);
        return out;
    };

    // S0, for every action: the plugin S2 places reads only the new root. Reported, never undone, and it never stops the install.
    MigrationReport relocated = migrate_content_root(journal, content_echomaps_root(nevr_root), lroot);
    for (std::string& note : relocated.notes) out.status = with_note(std::move(out.status), std::move(note));
    for (const Diagnostic& d : relocated.status.diagnostics()) out.status.add(Diagnostic{Severity::Warning, d.code, d.message, d.subject, {}});

    // S1: our own verified copy of the game file nevr replaces.
    std::string s1_sha;
    if (action != InstallAction::PluginOnly) {
        const fs::path host = bin_dir / std::wstring(kHostDll);
        if (file_exists(host)) {
            const Result<std::string> sha = sha256_file(host);
            if (!sha.has_value()) return fail(as_status(sha), {});
            s1_sha = sha.value();
            Result<std::size_t> row = journal.add({"S1", "host", host, backup / std::wstring(kHostDll), s1_sha, "pending"});
            if (!row.has_value()) return fail(as_status(row), {});
            Status copied = copy_verified(host, backup / std::wstring(kHostDll), s1_sha);
            journal.set_result(row.value(), copied.ok() ? "ok" : "error: " + first_message(copied));
            if (!copied.ok()) return fail(copied, {});
        }
    }

    // S2: the plugin (.tmp, then replace; an older different copy into backup first), then the config block.
    const fs::path plugin = plugin_target(nevr_root);
    const Result<std::string> bundled_sha = sha256_file(bundled_plugin);
    if (!bundled_sha.has_value()) return fail(as_status(bundled_sha), {});
    if (!file_exists(plugin) || sha256_or_empty(plugin) != bundled_sha.value()) {
        fs::path prior;
        if (file_exists(plugin)) {
            prior = backup / std::wstring(nevr_layout::kPluginsDir) / std::wstring(kPluginFile);
            const std::string old_sha = sha256_or_empty(plugin);
            Result<std::size_t> row = journal.add({"S2", "backup", plugin, prior, old_sha, "pending"});
            if (!row.has_value()) return fail(as_status(row), {"S2"});
            Status copied = copy_verified(plugin, prior, old_sha);
            journal.set_result(row.value(), copied.ok() ? "ok" : "error: " + first_message(copied));
            if (!copied.ok()) return fail(copied, {"S2"});
        }
        Result<std::size_t> row = journal.add({"S2", "put", prior, plugin, bundled_sha.value(), "pending"});
        if (!row.has_value()) return fail(as_status(row), {"S2"});
        Status placed = copy_verified(bundled_plugin, plugin, bundled_sha.value());
        journal.set_result(row.value(), placed.ok() ? "ok" : "error: " + first_message(placed));
        if (!placed.ok()) return fail(placed, {"S2"});
    }
    if (Status config = apply_config(&journal, "S2", nevr_root, backup, merge_plugin_block); !config.ok()) return fail(config, {"S2"});
    if (action == InstallAction::PluginOnly) {
        out.after = detect_nevr(bin_dir, nevr_root, bundled_plugin);
        return out;
    }

    // S3: the old loader, only for a writable BIN (otherwise nevr's installer moves dbgcore.dll aside itself).
    const bool writable = seams.dir_writable(bin_dir);
    if (writable && (action == InstallAction::Install || before.legacy.dbgcore.present)) {
        if (Status stashed = stash_legacy(journal, bin_dir); !stashed.ok()) return fail(stashed, {"S3", "S2"});
    }

    // S4: nevr's installer. Exit 1-3: it changed nothing or rolled itself back, so the old loader comes back.
    const InstallerCall call = run_installer_journaled(journal, "S4", pkg.installer_exe, install_args(pkg, bin_dir, before), seams, installer_sha);
    if (!call.status.ok()) return fail(call.status, {"S3", "S1"});
    const int exit = call.run.exit_code;
    if (exit >= 1 && exit <= 3) {
        return fail(refused("INSTALLER.FAILED", "nevr's installer exited " + std::to_string(exit) + " and changed nothing; the old loader is back. " +
                                                    call.run.stdout_json),
                    {"S3", "S1"});
    }
    const NevrInstallState installed = detect_nevr(bin_dir, nevr_root, bundled_plugin);
    const bool record_stale = !installed.record.present || installed.record.release != pkg.version;
    if (call.run.profile_mismatch || (call.run.elevated && exit == 0 && record_stale)) {
        return fail(refused("INSTALLER.PROFILE_MISMATCH", std::string(kProfileMismatch)), {"S4", "S3", "S1"});
    }
    if (exit != 0) {
        return fail(refused("INSTALLER.FAILED", "nevr's installer exited " + std::to_string(exit) + "; it was rolled back. " + call.run.stdout_json),
                    {"S4", "S3", "S1"});
    }

    // S5: verify, or roll back automatically (uninstall, then the old loader).
    if (const std::string why = verify_installed(installed, pkg, before, s1_sha, bin_dir, nevr_root); !why.empty()) {
        return fail(refused("VERIFY", "the nevr install did not verify (" + why + "); it was rolled back"), {"S4", "S3", "S1"});
    }

    if (action == InstallAction::Install) {
        // S6 and S7 are reported per item and never undo S1-S5.
        MigrationReport maps = migrate_maps(journal, bin_dir, lroot, choice.mode, writable);
        for (std::string& note : maps.notes) out.status = with_note(std::move(out.status), std::move(note));
        for (const Diagnostic& d : maps.status.diagnostics()) out.status.add(Diagnostic{Severity::Warning, d.code, d.message, d.subject, {}});
        if (Status index = write_maps_index(lroot, maps.migrated); !index.ok()) {
            out.status = with_note(std::move(out.status), "index.json was not written: " + first_message(index));
        }
        if (choice.clean_old_root) {
            if (Status cleaned = clean_old_root(journal, old_echomaps_root(nevr_root)); !cleaned.ok()) {
                out.status = with_note(std::move(out.status), first_message(cleaned));
            }
        }
    }
    out.after = detect_nevr(bin_dir, nevr_root, bundled_plugin);
    return out;
}

Status deploy_plugin_only(const fs::path& bundled_plugin, const fs::path& nevr_root) {
    return run_install(InstallAction::PluginOnly, {}, {}, {}, nevr_root, bundled_plugin, {}).status;
}

Status set_update_hold(const fs::path& nevr_root, const HoldState& hold) {
    if (Status config = apply_config(nullptr, {}, nevr_root, {}, [](std::string_view t) { return merge_update_pause(t, true); }); !config.ok()) {
        return config;
    }
    const std::string text = "held_api=" + std::to_string(hold.held_api) + "\nheld_version=" + hold.held_version + "\nreason=" + hold.reason + "\n";
    return write_file_atomic(nevr_root / std::wstring(nevr_layout::kStateDir) / L"hold.txt", text);
}

Status clear_update_hold(const fs::path& nevr_root) {
    if (Status config = apply_config(nullptr, {}, nevr_root, {}, [](std::string_view t) { return merge_update_pause(t, false); }); !config.ok()) {
        return config;
    }
    const fs::path hold = nevr_root / std::wstring(nevr_layout::kStateDir) / L"hold.txt";
    if (file_exists(hold) && !delete_file(hold)) return refused("HOLD", "could not remove hold.txt", path_utf8(hold));
    return {};
}

bool hold_can_end(const HoldState& hold, unsigned built_api) {
    return !hold.active || built_api >= hold.held_api;
}

}  // namespace echo::nevr

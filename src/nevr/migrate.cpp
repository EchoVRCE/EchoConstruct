// §3.2: the old layout. The old loader's files go into backup\<ts>\game\ (never deleted outright); maps move or
// copy from BIN\maps into LROOT\maps; the old %LOCALAPPDATA%\EchoMaps root is cleaned on request.
#include "local_internal.hpp"

#include <echo/distribution/kfclvl_format.hpp>

#include <algorithm>
#include <cwctype>

namespace echo::nevr::detail {

namespace {

bool name_starts_with_ci(const fs::path& p, std::wstring_view prefix) {
    const std::wstring name = p.filename().native();
    if (name.size() < prefix.size()) return false;
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (std::towlower(name[i]) != std::towlower(prefix[i])) return false;
    }
    return true;
}

bool has_extension_ci(const fs::path& p, std::wstring_view ext) {
    std::wstring e = p.extension().native();
    for (wchar_t& c : e) c = static_cast<wchar_t>(std::towlower(c));
    return e == ext;
}

std::vector<fs::path> regular_files(const fs::path& dir) {
    std::vector<fs::path> files;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file(ec)) files.push_back(it->path());
    }
    std::sort(files.begin(), files.end());
    return files;
}

void remove_empty_dirs(const fs::path& dir) {
    std::error_code ec;
    std::vector<fs::path> dirs;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_directory(ec)) dirs.push_back(it->path());
    }
    std::sort(dirs.begin(), dirs.end(), [](const fs::path& a, const fs::path& b) { return a.native().size() > b.native().size(); });
    for (const fs::path& d : dirs) fs::remove(d, ec);
    fs::remove(dir, ec);
}

// Copy into `to`, verify, delete `from`; one journal row written before and its result after.
Status stash_file(Journal& journal, const std::string& step, const fs::path& from, const fs::path& to) {
    const Result<std::string> sha = sha256_file(from);
    if (!sha.has_value()) return Status(std::vector<Diagnostic>(sha.diagnostics().begin(), sha.diagnostics().end()));
    Result<std::size_t> row = journal.add({step, "stash", from, to, sha.value(), "pending"});
    if (!row.has_value()) return Status(std::vector<Diagnostic>(row.diagnostics().begin(), row.diagnostics().end()));
    if (Status copied = copy_verified(from, to, sha.value()); !copied.ok()) {
        journal.set_result(row.value(), "error: " + first_message(copied));
        return copied;
    }
    if (!delete_file(from)) {
        journal.set_result(row.value(), "error: the original could not be deleted");
        return refused("LEGACY.DELETE", "Could not remove the old " + path_utf8(from) + " (it was backed up first). Close Echo VR if it is running, then try again.", path_utf8(from));
    }
    return journal.set_result(row.value(), "ok");
}

}  // namespace

std::vector<fs::path> legacy_files(const fs::path& bin_dir) {
    std::vector<fs::path> files;
    for (const fs::path& f : regular_files(bin_dir)) {
        if (name_starts_with_ci(f, L"dbgcore.dll")) files.push_back(f);   // dbgcore.dll and dbgcore.dll.bak*
    }
    for (const fs::path& f : regular_files(bin_dir / std::wstring(nevr_layout::kPluginsDir))) {
        if (name_starts_with_ci(f, kPluginFile)) files.push_back(f);    // EchoMapLoader.dll and .bak*
    }
    std::error_code ec;
    const fs::path testmap = bin_dir / L"maps" / L".testmap";
    std::vector<fs::path> staged;
    for (fs::recursive_directory_iterator it(testmap, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file(ec)) staged.push_back(it->path());
    }
    std::sort(staged.begin(), staged.end());
    files.insert(files.end(), staged.begin(), staged.end());
    return files;
}

Status stash_legacy(Journal& journal, const fs::path& bin_dir) {
    const fs::path game_backup = journal.backup_dir() / L"game";
    for (const fs::path& file : legacy_files(bin_dir)) {
        const fs::path relative = file.lexically_relative(bin_dir);
        if (Status stashed = stash_file(journal, "S3", file, game_backup / relative); !stashed.ok()) return stashed;
    }
    std::error_code ec;
    if (fs::is_directory(bin_dir / L"maps" / L".testmap", ec)) remove_empty_dirs(bin_dir / L"maps" / L".testmap");
    return {};
}

MigrationReport migrate_maps(Journal& journal, const fs::path& bin_dir, const fs::path& loader_root, MapMigrationChoice::Mode mode,
                             bool bin_writable) {
    MigrationReport report;
    const fs::path old_maps = bin_dir / L"maps";
    std::vector<fs::path> maps;
    for (const fs::path& f : regular_files(old_maps)) {
        if (has_extension_ci(f, L".kfclvl") && !kfclvl::is_quest_map_file_name(f.filename().native())) maps.push_back(f);
    }
    if (maps.empty()) return report;
    if (mode == MapMigrationChoice::Mode::Leave) {
        report.notes.push_back(std::to_string(maps.size()) + " map(s) left in " + path_utf8(old_maps) + "; the nevr loader does not read them");
        return report;
    }
    const fs::path new_maps = loader_root / L"maps";
    const bool move = mode == MapMigrationChoice::Mode::Move && bin_writable;
    if (mode == MapMigrationChoice::Mode::Move && !bin_writable) {
        report.notes.push_back("The game folder is not writable, so maps are copied, not moved");
    }
    for (const fs::path& source : maps) {
        const std::string name = path_utf8(source.filename());
        const fs::path dest = new_maps / source.filename();
        const Result<std::string> sha = sha256_file(source);
        if (!sha.has_value()) {
            report.notes.push_back("not migrated: " + name + ": " + first_message(sha));
            continue;
        }
        if (file_exists(dest)) {
            if (sha256_or_empty(dest) != sha.value()) {
                report.notes.push_back("not migrated: a different " + name + " is already in the nevr maps folder");
                continue;
            }
            report.migrated[name] = MapSource::Migrated;
            if (!move) continue;
            Result<std::size_t> row = journal.add({"S6", "stash", source, dest, sha.value(), "pending"});
            if (!row.has_value()) {
                report.status = Status(std::vector<Diagnostic>(row.diagnostics().begin(), row.diagnostics().end()));
                return report;
            }
            const bool deleted = delete_file(source);
            journal.set_result(row.value(), deleted ? "ok: identical copy already present" : "kept: the source could not be deleted");
            if (!deleted) report.notes.push_back(name + " is already in the nevr maps folder; the old copy could not be deleted and stays");
            continue;
        }
        Result<std::size_t> row = journal.add({"S6", move ? "move" : "put", move ? source : fs::path(), dest, sha.value(), "pending"});
        if (!row.has_value()) {
            report.status = Status(std::vector<Diagnostic>(row.diagnostics().begin(), row.diagnostics().end()));
            return report;
        }
        if (Status copied = copy_verified(source, dest, sha.value()); !copied.ok()) {
            journal.set_result(row.value(), "error: " + first_message(copied));
            report.notes.push_back("not migrated: " + name + ": " + first_message(copied));
            continue;
        }
        report.migrated[name] = MapSource::Migrated;
        if (move && !delete_file(source)) {
            journal.set_result(row.value(), "copied: the source could not be deleted");
            report.notes.push_back(name + " was copied, not moved: the original could not be deleted (it may be read-only)");
            continue;
        }
        journal.set_result(row.value(), "ok");
    }
    std::error_code ec;
    if (move && fs::is_directory(old_maps, ec) && fs::is_empty(old_maps, ec)) fs::remove(old_maps, ec);
    return report;
}

MigrationReport migrate_content_root(Journal& journal, const fs::path& old_root, const fs::path& loader_root) {
    MigrationReport report;
    std::error_code ec;
    if (old_root.empty() || !fs::is_directory(old_root, ec)) return report;
    const fs::path cache = old_root / L"cache";
    std::vector<fs::path> files;
    for (fs::recursive_directory_iterator it(old_root, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entry_ec;
        const fs::path& path = it->path();
        if (it.depth() == 0 && it->is_directory(entry_ec) && path.filename().native().size() == 5 && name_starts_with_ci(path, L"cache")) {
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_regular_file(entry_ec)) files.push_back(path);
    }
    std::sort(files.begin(), files.end());

    const fs::path aside = journal.backup_dir() / L"content-echomaps";
    std::size_t moved = 0;
    for (const fs::path& source : files) {
        const fs::path relative = source.lexically_relative(old_root);
        const std::string name = path_utf8(relative);
        const Result<std::string> sha = sha256_file(source);
        if (!sha.has_value()) {
            report.notes.push_back("not moved: " + name + ": " + first_message(sha));
            continue;
        }
        fs::path dest = loader_root / relative;
        const bool present = file_exists(dest);
        const bool identical = present && sha256_or_empty(dest) == sha.value();
        const bool set_aside = present && !identical;
        if (set_aside) dest = aside / relative;
        Result<std::size_t> row = journal.add({"S0", "relocate", source, dest, sha.value(), "pending"});
        if (!row.has_value()) {
            report.status = Status(std::vector<Diagnostic>(row.diagnostics().begin(), row.diagnostics().end()));
            return report;
        }
        if (!identical) {
            if (Status copied = copy_verified(source, dest, sha.value()); !copied.ok()) {
                journal.set_result(row.value(), "error: " + first_message(copied));
                report.notes.push_back("not moved: " + name + ": " + first_message(copied));
                continue;
            }
        }
        if (!delete_file(source)) {
            journal.set_result(row.value(), "copied: the source could not be deleted");
            report.notes.push_back(name + " was copied to " + path_utf8(dest) + ", but the original could not be deleted");
            continue;
        }
        journal.set_result(row.value(), identical ? "ok: identical copy already present" : "ok");
        ++moved;
        if (set_aside) {
            report.notes.push_back(name + ": a different copy is already in " + path_utf8(loader_root) + "; the old one is kept as " + path_utf8(dest));
        } else if (relative.parent_path() == fs::path(L"maps") && has_extension_ci(relative, L".kfclvl")) {
            report.migrated[path_utf8(relative.filename())] = MapSource::Migrated;
        }
    }

    if (fs::is_directory(cache, ec)) {
        Result<std::size_t> row = journal.add({"S0", "delete_tree", cache, {}, {}, "pending"});
        if (!row.has_value()) {
            report.status = Status(std::vector<Diagnostic>(row.diagnostics().begin(), row.diagnostics().end()));
            return report;
        }
        fs::remove_all(cache, ec);
        journal.set_result(row.value(), ec ? "error: " + ec.message() : "ok: the cache is rebuilt from the maps");
    }
    remove_empty_dirs(old_root);
    if (fs::exists(old_root, ec)) {
        report.status = refused("CONTENT_ROOT", path_utf8(old_root) + " could not be emptied, so nevr still refuses every content pack. "
                                                "Close Echo VR, then run the nevr step again.", path_utf8(old_root));
    } else {
        report.notes.push_back("Moved " + std::to_string(moved) + " file(s) from " + path_utf8(old_root) + " to " + path_utf8(loader_root) +
                               ": nevr reads every folder in content\\ as a content pack, and refused this one and any real pack beside it.");
    }
    return report;
}

Status clean_old_root(Journal& journal, const fs::path& old_root) {
    std::error_code ec;
    if (old_root.empty() || !fs::is_directory(old_root, ec)) return {};
    const fs::path cache = old_root / L"cache";
    if (fs::is_directory(cache, ec)) {
        Result<std::size_t> row = journal.add({"S7", "delete_tree", cache, {}, {}, "pending"});
        if (!row.has_value()) return Status(std::vector<Diagnostic>(row.diagnostics().begin(), row.diagnostics().end()));
        fs::remove_all(cache, ec);
        journal.set_result(row.value(), ec ? "error: " + ec.message() : "ok");
        if (ec) return refused("OLD_ROOT.CACHE", "could not delete the old cache folder: " + ec.message(), path_utf8(cache));
    }
    for (const fs::path& f : regular_files(old_root)) {
        if (!has_extension_ci(f, L".log")) continue;
        if (Status stashed = stash_file(journal, "S7", f, journal.backup_dir() / L"EchoMaps" / f.filename()); !stashed.ok()) return stashed;
    }
    return {};
}

}  // namespace echo::nevr::detail

// Changing a game folder. Every change is written to a journal before it is made, so one that was cut short can be put
// back. hid.dll is what the game loads: it goes in last and comes out first.
#include "evr_internal.hpp"

#include <windows.h>

#include <algorithm>
#include <cstdio>

namespace echo::evr {

using namespace detail;

namespace {

constexpr std::string_view kMagic = "# echoconstruct evr journal 1";

// dir: `to` was created. put, state: `to` was written with `sha256`; `from` is our backup of the earlier file, if any.
// move: `from` went to `to` in the backup. done, undone: the end of the change.
struct Row {
    std::string action;
    fs::path    from, to;
    std::string sha256;
};

class Journal {
public:
    fs::path         file, bin;
    std::string      version;
    std::vector<Row> rows;

    Problem add(Row row) {
        rows.push_back(std::move(row));
        return save();
    }
    Problem save() const {
        std::string text = std::string(kMagic) + "\n# bin\t" + path_utf8(bin) + "\n# version\t" + version + "\n";
        for (const Row& r : rows) text += r.action + "\t" + path_utf8(r.from) + "\t" + path_utf8(r.to) + "\t" + r.sha256 + "\n";
        Problem written = write_file(file, text);
        if (!written.ok()) written.reason = Reason::BackupFailed;
        return written;
    }
    bool ended(std::string_view how) const { return !rows.empty() && rows.back().action == how; }
};

std::vector<std::string> split(std::string_view text, char separator) {
    std::vector<std::string> parts;
    for (;;) {
        const std::size_t at = text.find(separator);
        parts.emplace_back(text.substr(0, at));
        if (at == std::string_view::npos) return parts;
        text.remove_prefix(at + 1);
    }
}

std::optional<Journal> load_journal(const fs::path& file) {
    const auto text = read_file(file, 64ull << 20);
    if (!text || !text->starts_with(kMagic)) return std::nullopt;
    Journal journal;
    journal.file = file;
    for (const std::string& line : split(*text, '\n')) {
        const std::vector<std::string> cells = split(line, '\t');
        if (cells.size() == 2 && cells[0] == "# bin") journal.bin = path_from_utf8(cells[1]);
        else if (cells.size() == 2 && cells[0] == "# version") journal.version = cells[1];
        else if (cells.size() == 4) journal.rows.push_back({cells[0], path_from_utf8(cells[1]), path_from_utf8(cells[2]), cells[3]});
    }
    return journal;
}

fs::path plain(const fs::path& path) {
    std::error_code ec;
    const fs::path full = fs::absolute(path, ec);
    return (ec ? path : full).lexically_normal().make_preferred();
}

bool same_folder(const fs::path& a, const fs::path& b) { return _wcsicmp(plain(a).c_str(), plain(b).c_str()) == 0; }

fs::path backups_dir(const Seams& seams) { return seams.work_dir / L"backup"; }

// The newest change of this folder that was not undone.
std::optional<Journal> last_change(const fs::path& bin, const Seams& seams) {
    std::vector<fs::path> dirs;
    std::error_code ec;
    for (fs::directory_iterator it(backups_dir(seams), ec), end; !ec && it != end; it.increment(ec)) dirs.push_back(it->path());
    std::sort(dirs.rbegin(), dirs.rend());
    for (const fs::path& dir : dirs) {
        auto journal = load_journal(dir / L"journal.tsv");
        if (journal && same_folder(journal->bin, bin) && !journal->ended("undone")) return journal;
    }
    return std::nullopt;
}

Problem start_journal(Journal& journal, const Seams& seams) {
    std::error_code ec;
    fs::create_directories(backups_dir(seams), ec);
    SYSTEMTIME t;
    GetSystemTime(&t);
    // Names sort by age; the last number keeps two changes in one second apart.
    for (int n = 1; n < 1000; ++n) {
        wchar_t name[48];
        swprintf_s(name, L"%04d%02d%02dT%02d%02d%02dZ-%03d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, n);
        const fs::path dir = backups_dir(seams) / name;
        if (CreateDirectoryW(dir.c_str(), nullptr)) {
            journal.file = dir / L"journal.tsv";
            return journal.save();
        }
        if (GetLastError() != ERROR_ALREADY_EXISTS) break;
    }
    return problem(Reason::BackupFailed, backups_dir(seams));
}

fs::path backup_path(const Journal& journal, const fs::path& file) {
    return journal.file.parent_path() / L"game" / file.lexically_relative(journal.bin);
}

Problem make_dirs(Journal& journal, const fs::path& dir, const Seams& seams) {
    std::error_code ec;
    if (fs::is_directory(dir, ec)) return {};
    if (Problem parent = make_dirs(journal, dir.parent_path(), seams); !parent.ok()) return parent;
    if (Problem noted = journal.add({"dir", {}, dir, {}}); !noted.ok()) return noted;
    seams.before_write();
    return CreateDirectoryW(dir.c_str(), nullptr) ? Problem{} : problem(Reason::WriteFailed, dir, "Windows error " + std::to_string(GetLastError()));
}

// ── Undo ──

bool undo_put(const Row& row, const std::string& version, std::vector<std::string>& kept) {
    const std::string live = sha256_file(row.to), prior = row.from.empty() ? std::string() : sha256_file(row.from);
    if (live == prior) return true;   // never written, or put back already
    bool ours = live == row.sha256;
    if (!ours && row.action == "state") {
        // The runtime counts its starts in state.json. It is still ours to put back while it names only our version.
        const auto now = parse_state(read_file(row.to, kMaxManifestBytes).value_or(""));
        ours = now && now->installed == version && now->pending.empty();
    }
    if (!ours) {
        kept.push_back(path_utf8(row.to));
        return true;
    }
    return row.from.empty() ? delete_file(row.to) : copy_checked(row.from, row.to, prior).ok();
}

bool undo_move(const Row& row, std::vector<std::string>& kept) {
    if (file_exists(row.from)) {
        if (file_exists(row.to) && sha256_file(row.from) != row.sha256) kept.push_back(path_utf8(row.from));
        return true;
    }
    return copy_checked(row.to, row.from, row.sha256).ok();
}

// hid.dll was replaced by someone else since: undoing the rest would pull the files out from under it.
bool loader_changed(const Journal& journal) {
    for (const Row& row : journal.rows) {
        if (row.action != "put" || row.to.filename() != kLoaderDll) continue;
        const std::string live = sha256_file(row.to);
        if (!live.empty() && live != row.sha256) return true;
    }
    return false;
}

Problem undo(Journal& journal, std::vector<std::string>& kept) {
    if (loader_changed(journal)) return problem(Reason::ChangedSince, journal.bin / kLoaderDll);
    for (auto row = journal.rows.rbegin(); row != journal.rows.rend(); ++row) {
        bool undone = true;
        if (row->action == "put" || row->action == "state") undone = undo_put(*row, journal.version, kept);
        else if (row->action == "move") undone = undo_move(*row, kept);
        else if (row->action == "dir") RemoveDirectoryW(row->to.c_str());   // stays when something else is in it
        if (!undone) return problem(Reason::WriteFailed, row->to);
        for (const fs::path& file : {row->from, row->to}) {
            if (!file.empty()) DeleteFileW(temporary_name(file).c_str());
        }
    }
    return journal.add({"undone", {}, {}, {}});
}

// ── Install ──

struct Change {
    std::string   action;
    fs::path      from, to;   // `from` empty: `text` is written
    std::string   text, sha256;
    std::uint64_t size = 0;
};

struct Work {
    Problem             refusal;
    bool                needs_files = false, needs_loader = false;
    std::vector<Change> changes;   // in order
};

Problem check_folder(const fs::path& bin, const Seams& seams) {
    if (!file_exists(bin / kGameExe)) return problem(Reason::NotAGameFolder, bin);
    if (seams.game_running()) return problem(Reason::GameRunning, kGameExe);
    for (const fs::path& dir : {plugins_dir(bin), plugins_dir(bin) / L"versions", plugins_dir(bin) / L"staging"}) {
        if (is_link(dir)) return problem(Reason::LinkedFolder, dir);
    }
    if (!dir_writable(bin)) return problem(Reason::NotWritable, bin);
    return {};
}

Change text_change(std::string action, fs::path to, std::string text) {
    Change change{std::move(action), {}, std::move(to), std::move(text), {}, 0};
    change.sha256 = sha256_bytes(change.text);
    change.size = change.text.size();
    return change;
}

Work plan_work(const fs::path& bin, const Release& release, const Seams& seams) {
    Work work;
    const auto refuse = [&](Problem why) {
        work.refusal = std::move(why);
        return work;
    };
    if (Problem folder = check_folder(bin, seams); !folder.ok()) return refuse(folder);
    if (has_nevr(bin)) return refuse(problem(Reason::NevrPresent, bin / L"BugSplat64.dll"));
    const HidDll hid = hid_dll_owner(bin);
    if (hid == HidDll::Other) return refuse(problem(Reason::ForeignHidDll, bin / kLoaderDll));

    const fs::path state_file = plugins_dir(bin) / L"state.json";
    const std::string state_text = read_file(state_file, kMaxManifestBytes).value_or("");
    const auto state = parse_state(state_text);
    const std::string installed = state ? state->installed : std::string();
    // A complete version stays when it is newer, a beta too, or when this release failed to start here before.
    const bool complete = !installed.empty() && verify_release_folder(version_dir(bin, installed), seams).release;
    const bool failed_before = state && std::ranges::find(state->bad, release.version) != state->bad.end();
    const bool update = complete && !failed_before && parse_version(installed) < parse_version(release.version);
    work.needs_files = !complete || update;
    work.needs_loader = hid == HidDll::None;

    const fs::path downloads = download_dir(seams.work_dir, release.version);
    if (work.needs_files) {
        if (!installed.empty() && parse_version(release.version) < parse_version(installed)) return refuse(problem(Reason::OlderThanInstalled, installed));
        if (failed_before) return refuse(problem(Reason::FailedToStartBefore, release.version));
        const fs::path dir = version_dir(bin, release.version);
        if (is_link(dir)) return refuse(problem(Reason::LinkedFolder, dir));
        for (const ReleaseFile& file : release.files) {
            const fs::path name = path_from_utf8(file.path), to = dir / name;
            if (sha256_file(to) != file.sha256) work.changes.push_back({"put", downloads / L"files" / name, to, {}, file.sha256, file.size});
        }
        for (const LicenceFile& licence : licences_missing_from(release)) {
            Change text = text_change("put", dir / licence.name, licence.text);
            if (sha256_file(text.to) != text.sha256) work.changes.push_back(std::move(text));
        }
        Change manifest = text_change("put", dir / kManifestFile, release.envelope);
        if (sha256_file(manifest.to) != manifest.sha256) work.changes.push_back(std::move(manifest));
        if (installed != release.version || !state->pending.empty()) {
            work.changes.push_back(text_change("state", state_file, state ? choose_version(state_text, release.version) : new_state(release.version)));
        }
    }
    if (work.needs_loader) work.changes.push_back({"put", downloads / kLoaderDll, bin / kLoaderDll, {}, seams.loader.sha256, seams.loader.size});

    std::uint64_t needed = kSpaceMargin;
    for (const Change& change : work.changes) needed += change.size;
    if (!work.changes.empty() && seams.free_bytes(bin) < needed) return refuse(problem(Reason::NoSpace, bin, std::to_string(needed)));
    return work;
}

Problem apply(Journal& journal, const Change& change, const Seams& seams) {
    if (Problem dirs = make_dirs(journal, change.to.parent_path(), seams); !dirs.ok()) return dirs;
    Row row{change.action, {}, change.to, change.sha256};
    if (file_exists(change.to)) {
        row.from = backup_path(journal, change.to);
        if (Problem kept = copy_checked(change.to, row.from, sha256_file(change.to)); !kept.ok()) return problem(Reason::BackupFailed, change.to, kept.detail);
    }
    if (Problem noted = journal.add(std::move(row)); !noted.ok()) return noted;
    seams.before_write();
    return change.from.empty() ? write_file(change.to, change.text) : copy_checked(change.from, change.to, change.sha256);
}

ChangeResult put_back(ChangeResult result, Journal& journal, Problem why) {
    result.problem = std::move(why);
    result.put_back = undo(journal, result.kept);
    return result;
}

ChangeResult finish(ChangeResult result, Journal& journal, const Seams& seams) {
    seams.before_write();
    if (Problem done = journal.add({"done", {}, {}, {}}); !done.ok()) {
        journal.rows.pop_back();
        return put_back(std::move(result), journal, done);
    }
    return result;
}

Problem recover(const fs::path& bin, const Seams& seams) {
    auto journal = last_change(bin, seams);
    if (!journal || journal->ended("done")) return {};
    if (Problem folder = check_folder(bin, seams); !folder.ok()) return folder;
    std::vector<std::string> kept;
    return undo(*journal, kept);
}

// ── Remove ──

// False when there is a link among them: nothing behind one is ours.
bool list_files(const fs::path& dir, std::vector<fs::path>& files) {
    if (is_link(dir)) return false;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (is_link(it->path())) return false;
        if (!it->is_directory(ec)) files.push_back(it->path());
        else if (!list_files(it->path(), files)) return false;
    }
    return true;
}

void drop_empty_dirs(const fs::path& dir) {
    if (is_link(dir)) return;
    std::vector<fs::path> dirs;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_directory(ec)) dirs.push_back(it->path());
    }
    for (const fs::path& child : dirs) drop_empty_dirs(child);
    RemoveDirectoryW(dir.c_str());
}

Problem move_out(Journal& journal, const fs::path& file, const Seams& seams) {
    const fs::path backup = backup_path(journal, file);
    const std::string sha256 = sha256_file(file);
    if (Problem noted = journal.add({"move", file, backup, sha256}); !noted.ok()) return noted;
    seams.before_write();
    if (Problem kept = copy_checked(file, backup, sha256); !kept.ok()) return problem(Reason::BackupFailed, file, kept.detail);
    seams.before_write();
    return delete_file(file) ? Problem{} : problem(Reason::WriteFailed, file);
}

}  // namespace

InstallPlan plan_install(const fs::path& bin_in, const Release& release, const Seams& seams_in) {
    const Seams seams = with_defaults(seams_in);
    const fs::path bin = plain(bin_in);
    InstallPlan plan;
    plan.downloads = download_dir(seams.work_dir, release.version);
    plan.backups = backups_dir(seams);
    const ReleaseCheck check = verify_release(release.envelope, seams);
    if (!check.release) {
        plan.refusal = check.problem;
        return plan;
    }
    const Work work = plan_work(bin, *check.release, seams);
    plan.refusal = work.refusal;
    for (const Change& change : work.changes) plan.files.push_back({change.to, change.size, file_exists(change.to)});
    plan.download_bytes = (work.needs_files ? check.release->total_bytes : 0) + (work.needs_loader ? seams.loader.size : 0);
    return plan;
}

ChangeResult run_install(const fs::path& bin_in, const Release& offered, const Seams& seams_in, Progress& progress) {
    const Seams seams = with_defaults(seams_in);
    const fs::path bin = plain(bin_in);
    ChangeResult result;
    const auto refuse = [&](Problem why) {
        result.problem = std::move(why);
        return result;
    };
    if (seams.work_dir.empty()) return refuse(problem(Reason::BackupFailed, "work_dir"));
    const ReleaseCheck check = verify_release(offered.envelope, seams);
    if (!check.release) return refuse(check.problem);
    if (Problem earlier = recover(bin, seams); !earlier.ok()) return refuse(earlier);

    Release wanted = *check.release;
    Work work = plan_work(bin, wanted, seams);
    if (!work.refusal.ok()) return refuse(work.refusal);
    if (work.changes.empty()) return result;
    if (!work.needs_files) {
        wanted.files.clear();
        wanted.total_bytes = 0;
    }
    if (Problem download = download_release(wanted, work.needs_loader, seams, progress); !download.ok()) return refuse(download);

    // The download took a while: look at the folder again.
    work = plan_work(bin, *check.release, seams);
    if (!work.refusal.ok()) return refuse(work.refusal);

    Journal journal;
    journal.bin = bin;
    journal.version = check.release->version;
    if (Problem started = start_journal(journal, seams); !started.ok()) return refuse(started);
    result.journal = journal.file;
    for (const Change& change : work.changes) {
        if (Problem applied = apply(journal, change, seams); !applied.ok()) return put_back(std::move(result), journal, applied);
    }
    return finish(std::move(result), journal, seams);
}

ChangeResult remove_runtime(const fs::path& bin_in, const Seams& seams_in) {
    const Seams seams = with_defaults(seams_in);
    const fs::path bin = plain(bin_in), plugins = plugins_dir(bin);
    ChangeResult result;
    const auto refuse = [&](Problem why) {
        result.problem = std::move(why);
        return result;
    };
    if (seams.work_dir.empty()) return refuse(problem(Reason::BackupFailed, "work_dir"));
    if (Problem folder = check_folder(bin, seams); !folder.ok()) return refuse(folder);
    if (Problem earlier = recover(bin, seams); !earlier.ok()) return refuse(earlier);

    std::vector<fs::path> files;
    if (hid_dll_owner(bin) == HidDll::EvrRuntime) files.push_back(bin / kLoaderDll);
    for (const wchar_t* name : {L"state.json", L"state.json.tmp", L"channel.json", L"update.lock", L"evr-loader.log", L"evr-runtime.log"}) {
        if (file_exists(plugins / name)) files.push_back(plugins / name);
    }
    for (const fs::path& dir : {plugins / L"versions", plugins / L"staging"}) {
        if (!list_files(dir, files)) return refuse(problem(Reason::LinkedFolder, dir));
    }
    if (files.empty()) return refuse(problem(Reason::NotInstalled, bin));
    std::uint64_t needed = kSpaceMargin;
    std::error_code ec;
    for (const fs::path& file : files) needed += fs::file_size(file, ec);
    if (seams.free_bytes(seams.work_dir) < needed) return refuse(problem(Reason::NoSpace, seams.work_dir, std::to_string(needed)));

    Journal journal;
    journal.bin = bin;
    if (Problem started = start_journal(journal, seams); !started.ok()) return refuse(started);
    result.journal = journal.file;
    for (const fs::path& file : files) {
        if (Problem moved = move_out(journal, file, seams); !moved.ok()) return put_back(std::move(result), journal, moved);
    }
    for (const fs::path& dir : {plugins / L"versions", plugins / L"staging"}) drop_empty_dirs(dir);
    RemoveDirectoryW(plugins.c_str());   // stays when anything is left in it
    return finish(std::move(result), journal, seams);
}

ChangeResult undo_last(const fs::path& bin_in, const Seams& seams_in) {
    const Seams seams = with_defaults(seams_in);
    const fs::path bin = plain(bin_in);
    ChangeResult result;
    auto journal = last_change(bin, seams);
    if (!journal) {
        result.problem = problem(Reason::NothingToUndo, bin);
        return result;
    }
    result.problem = check_folder(bin, seams);
    if (!result.problem.ok()) return result;
    result.journal = journal->file;
    result.problem = undo(*journal, result.kept);
    return result;
}

bool was_interrupted(const fs::path& bin, const Seams& seams) {
    const auto journal = last_change(bin, seams);
    return journal && !journal->ended("done");
}

}  // namespace echo::evr

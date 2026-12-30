#include "local_internal.hpp"

namespace echo::nevr {

namespace fs = std::filesystem;
using namespace detail;

namespace {

constexpr std::string_view kMagic = "# echoconstruct nevr journal 1";
constexpr std::string_view kColumns = "step\taction\tfrom\tto\tsha256\tresult";

std::string field(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
        if (c == '\t' || c == '\n' || c == '\r') c = ' ';
    }
    return out;
}

std::string path_field(const fs::path& p) { return field(path_utf8(p)); }

std::vector<std::string_view> split_tabs(std::string_view line) {
    std::vector<std::string_view> parts;
    std::size_t at = 0;
    for (;;) {
        const std::size_t tab = line.find('\t', at);
        parts.push_back(line.substr(at, tab == std::string_view::npos ? std::string_view::npos : tab - at));
        if (tab == std::string_view::npos) return parts;
        at = tab + 1;
    }
}

}  // namespace

namespace detail {

Result<Journal> Journal::create(const fs::path& backup_dir, JournalMeta meta) {
    Journal journal;
    journal.file_ = backup_dir / L"journal.tsv";
    journal.meta_ = std::move(meta);
    if (Status written = journal.flush(); !written.ok()) return std::vector<Diagnostic>(written.diagnostics().begin(), written.diagnostics().end());
    return journal;
}

Result<Journal> Journal::load(const fs::path& journal_file) {
    const Result<std::string> text = read_text(journal_file);
    if (!text.has_value()) return std::vector<Diagnostic>(text.diagnostics().begin(), text.diagnostics().end());
    Journal journal;
    journal.file_ = journal_file;
    bool magic = false, columns = false;
    std::size_t at = 0;
    const std::string& t = text.value();
    while (at < t.size()) {
        std::size_t end = t.find('\n', at);
        if (end == std::string::npos) end = t.size();
        std::string_view line(t.data() + at, end - at);
        at = end + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty()) continue;
        if (line == kMagic) { magic = true; continue; }
        if (line == kColumns) { columns = true; continue; }
        const std::vector<std::string_view> parts = split_tabs(line);
        if (line.front() == '#') {
            if (parts.size() != 2) continue;
            const std::string_view key = parts[0].substr(2);
            const fs::path value = path_from_utf8(parts[1]);
            if (key == "bin") journal.meta_.bin_dir = value;
            else if (key == "nevr_root") journal.meta_.nevr_root = value;
            else if (key == "package") journal.meta_.package_dir = value;
            else if (key == "installer") journal.meta_.installer = value;
            else if (key == "version") journal.meta_.version = std::string(parts[1]);
            continue;
        }
        if (!columns || parts.size() != 6) {
            return std::vector{refusal("JOURNAL.PARSE", "EchoConstruct's record of what it changed in the game folder is damaged (row '" + std::string(line) + "'), so nothing was changed there. Copy details and report it.", path_utf8(journal_file))};
        }
        journal.rows_.push_back({std::string(parts[0]), std::string(parts[1]), parts[2].empty() ? fs::path() : path_from_utf8(parts[2]),
                                 parts[3].empty() ? fs::path() : path_from_utf8(parts[3]), std::string(parts[4]), std::string(parts[5])});
    }
    if (!magic) return std::vector{refusal("JOURNAL.PARSE", "EchoConstruct's record of what it changed in the game folder is not one it wrote, so nothing was changed there. Copy details and report it.", path_utf8(journal_file))};
    return journal;
}

Status Journal::flush() const {
    std::string text = std::string(kMagic) + "\n";
    text += "# bin\t" + path_field(meta_.bin_dir) + "\n";
    text += "# nevr_root\t" + path_field(meta_.nevr_root) + "\n";
    text += "# package\t" + path_field(meta_.package_dir) + "\n";
    text += "# installer\t" + path_field(meta_.installer) + "\n";
    text += "# version\t" + field(meta_.version) + "\n";
    text += std::string(kColumns) + "\n";
    for (const JournalRow& r : rows_) {
        text += field(r.step) + "\t" + field(r.action) + "\t" + path_field(r.from) + "\t" + path_field(r.to) + "\t" + field(r.sha256) + "\t" +
                field(r.result) + "\n";
    }
    return write_file_atomic(file_, text);
}

Result<std::size_t> Journal::add(JournalRow row) {
    rows_.push_back(std::move(row));
    if (Status written = flush(); !written.ok()) {
        rows_.pop_back();
        return std::vector<Diagnostic>(written.diagnostics().begin(), written.diagnostics().end());
    }
    return rows_.size() - 1;
}

Status Journal::set_result(std::size_t row, std::string result) {
    rows_.at(row).result = std::move(result);
    return flush();
}

namespace {

enum class Undo { Nothing, Undone, Refused, Stop };
struct UndoStep { Undo kind = Undo::Nothing; std::string line, result; };

std::string quoted(const fs::path& p) { return "\"" + path_utf8(p) + "\""; }

std::string manual_restore(const JournalRow& r) {
    if (r.action == "stash" || r.action == "host") return "Copy " + quoted(r.to) + " back to " + quoted(r.from) + ".";
    if (r.action == "move") return "Copy " + quoted(r.to) + " back to " + quoted(r.from) + ", then delete " + quoted(r.to) + ".";
    if (r.action == "put") {
        return r.from.empty() ? "Delete " + quoted(r.to) + "." : "Copy " + quoted(r.from) + " over " + quoted(r.to) + ".";
    }
    if (r.action == "config") return "Remove the EchoConstruct: EchoMapLoader block from " + quoted(r.to) + ".";
    return {};
}

bool needs_manual_restore(const JournalRow& r) {
    return r.result.rfind("undone", 0) != 0 && !manual_restore(r).empty();
}

int exit_code_of(std::string_view result) {
    const std::size_t at = result.find("exit=");
    if (at == std::string_view::npos) return -1;
    return std::atoi(std::string(result.substr(at + 5)).c_str());
}

UndoStep undo_one(const JournalRow& r, const JournalMeta& meta, bool dry, const LocalSeams& seams) {
    const auto copy_back = [&](const fs::path& from, const fs::path& to, const std::string& sha) -> std::optional<std::string> {
        if (dry) return std::nullopt;
        const Status copied = copy_verified(from, to, sha);
        if (!copied.ok()) return first_message(copied);
        return std::nullopt;
    };
    const std::string live_sha = r.to.empty() ? std::string() : sha256_or_empty(r.to);

    if (r.action == "host") {
        const std::string now = sha256_or_empty(r.from);
        if (now == r.sha256) return {};
        if (sha256_or_empty(r.to) != r.sha256) return {Undo::Refused, "Not restored: our backup " + quoted(r.to) + " of " + quoted(r.from) + " is missing or changed."};
        if (auto error = copy_back(r.to, r.from, r.sha256)) return {Undo::Refused, "Not restored: " + quoted(r.from) + ": " + *error};
        return {Undo::Undone, "Restore " + quoted(r.from) + " from our backup."};
    }
    if (r.action == "stash") {
        if (file_exists(r.from)) {
            if (sha256_or_empty(r.from) == r.sha256) return {};
            return {Undo::Refused, "Not restored: " + quoted(r.from) + " was changed by someone else since the backup."};
        }
        if (live_sha != r.sha256) return {Undo::Refused, "Not restored: the kept copy " + quoted(r.to) + " is missing or changed."};
        if (auto error = copy_back(r.to, r.from, r.sha256)) return {Undo::Refused, "Not restored: " + quoted(r.from) + ": " + *error};
        return {Undo::Undone, "Restore " + quoted(r.from) + " from " + quoted(r.to) + "."};
    }
    if (r.action == "move") {
        const bool dest_present = file_exists(r.to);
        if (dest_present && live_sha != r.sha256) {
            return {Undo::Refused, "Not restored: " + quoted(r.to) + " changed after it was moved there; it is left as it is."};
        }
        if (!file_exists(r.from)) {
            if (!dest_present) return {Undo::Refused, "Not restored: both " + quoted(r.from) + " and " + quoted(r.to) + " are gone."};
            if (auto error = copy_back(r.to, r.from, r.sha256)) return {Undo::Refused, "Not restored: " + quoted(r.from) + ": " + *error};
        } else if (!dest_present) {
            return {};
        }
        if (!dry && !delete_file(r.to)) return {Undo::Refused, "Restored " + quoted(r.from) + ", but could not delete " + quoted(r.to) + "."};
        return {Undo::Undone, "Move " + quoted(r.to) + " back to " + quoted(r.from) + "."};
    }
    if (r.action == "put") {
        if (!file_exists(r.to)) {
            if (r.from.empty() || !file_exists(r.from)) return {};
            if (auto error = copy_back(r.from, r.to, sha256_or_empty(r.from))) return {Undo::Refused, "Not restored: " + quoted(r.to) + ": " + *error};
            return {Undo::Undone, "Restore " + quoted(r.to) + " from " + quoted(r.from) + "."};
        }
        if (live_sha != r.sha256) return {Undo::Refused, "Not restored: " + quoted(r.to) + " changed since the editor wrote it; it is left as it is."};
        if (!r.from.empty()) {
            if (auto error = copy_back(r.from, r.to, sha256_or_empty(r.from))) return {Undo::Refused, "Not restored: " + quoted(r.to) + ": " + *error};
            return {Undo::Undone, "Restore the previous " + quoted(r.to) + " from " + quoted(r.from) + "."};
        }
        if (!dry && !delete_file(r.to)) return {Undo::Refused, "Not removed: " + quoted(r.to) + " could not be deleted."};
        return {Undo::Undone, "Remove " + quoted(r.to) + "."};
    }
    if (r.action == "config") {
        if (!file_exists(r.to)) return {};
        if (live_sha == r.sha256) {
            if (!r.from.empty()) {
                if (auto error = copy_back(r.from, r.to, sha256_or_empty(r.from))) return {Undo::Refused, "Not restored: " + quoted(r.to) + ": " + *error};
                return {Undo::Undone, "Restore " + quoted(r.to) + " from " + quoted(r.from) + "."};
            }
            if (!dry && !delete_file(r.to)) return {Undo::Refused, "Not removed: " + quoted(r.to) + " could not be deleted."};
            return {Undo::Undone, "Remove " + quoted(r.to) + ", which the editor created."};
        }
        const Result<std::string> text = read_text(r.to);
        if (!text.has_value()) return {Undo::Refused, "Not restored: " + quoted(r.to) + " could not be read."};
        const Result<std::string> without = remove_plugin_block(text.value());
        if (!without.has_value()) return {Undo::Refused, "Not restored: " + first_message(without)};
        if (without.value() == text.value()) return {};
        if (!dry) {
            if (Status written = write_file_atomic(r.to, without.value()); !written.ok()) return {Undo::Refused, "Not restored: " + first_message(written)};
        }
        return {Undo::Undone, "Remove the EchoMapLoader block from " + quoted(r.to) + " (the rest of the file changed since, and is kept)."};
    }
    if (r.action == "run") {
        const int exit = exit_code_of(r.result);
        if ((exit >= 1 && exit <= 3) || r.result.rfind("refused", 0) == 0 || r.result.rfind("error", 0) == 0) return {};
        const fs::path& installer = meta.installer;
        const std::string manual = "Run uninstall.ps1 -Dir " + quoted(meta.bin_dir) + " from " + quoted(meta.package_dir) + " as administrator.";
        const bool elevate = !seams.dir_writable(meta.bin_dir);
        const std::string line = "Run " + quoted(installer) + " pc uninstall --dir " + quoted(meta.bin_dir) + (elevate ? " (elevated)." : ".");
        if (dry) return {Undo::Undone, line};
        if (!file_exists(installer)) return {Undo::Stop, manual, "refused: installer missing"};
        if (elevate) {
            if (Status signed_ok = seams.recheck_signed(installer); !signed_ok.ok()) {
                return {Undo::Stop, manual, "refused: " + first_message(signed_ok)};
            }
        }
        const Result<RunResult> run = seams.run_installer(installer, {L"pc", L"uninstall", L"--dir", r.to.native()}, elevate);
        const std::string elevated = std::string(" elevated=") + (elevate ? "1" : "0");
        if (!run.has_value()) return {Undo::Stop, manual, "uninstall failed:" + elevated + " " + first_message(run)};
        const int code = run.value().exit_code;
        if (code != 0 && code != 3) return {Undo::Stop, manual, "uninstall exit=" + std::to_string(code) + elevated};
        return {Undo::Undone, line, "undone exit=" + std::to_string(code) + elevated};
    }
    return {};
}

}  // namespace

UndoReport undo_rows(Journal& journal, const std::set<std::string>& steps, bool dry_run, const LocalSeams& seams_in,
                     std::vector<std::string>* lines) {
    const LocalSeams seams = with_defaults(seams_in);
    UndoReport report;
    bool undone = false, failed = false;
    const std::vector<JournalRow> rows = journal.rows();
    for (std::size_t i = rows.size(); i-- > 0;) {
        const JournalRow& row = rows[i];
        if (!steps.empty() && !steps.contains(row.step)) continue;
        if (row.result.rfind("undone", 0) == 0) continue;
        UndoStep step = undo_one(row, journal.meta(), dry_run, seams);
        if (step.kind == Undo::Nothing) continue;
        if (lines && !step.line.empty()) lines->push_back(step.line);
        if (step.kind == Undo::Undone) {
            undone = true;
            if (!dry_run) journal.set_result(i, step.result.empty() ? "undone" : step.result);
            continue;
        }
        failed = true;
        if (step.kind == Undo::Refused) {
            report.manual_steps.push_back(step.line);
            if (!dry_run) journal.set_result(i, "refused: " + step.line);
            continue;
        }
        // The uninstall did not complete: restoring the old loader beside a live nevr host would break both, so the
        // remaining rows become the manual restore list after the uninstall step.
        if (!dry_run) journal.set_result(i, step.result);
        report.manual_steps.push_back(step.line);
        for (std::size_t j = i; j-- > 0;) {
            if (!steps.empty() && !steps.contains(rows[j].step)) continue;
            if (needs_manual_restore(rows[j])) report.manual_steps.push_back(manual_restore(rows[j]));
        }
        break;
    }
    report.result = failed ? RollbackResult::NotDone : undone ? RollbackResult::Done : RollbackResult::NotNeeded;
    return report;
}

}  // namespace detail

RollbackResult rollback(const fs::path& journal_file, bool dry_run, const LocalSeams& seams, std::vector<std::string>* lines) {
    Result<Journal> journal = Journal::load(journal_file);
    if (!journal.has_value()) {
        if (lines) lines->push_back("The journal could not be read: " + first_message(journal));
        return RollbackResult::NotDone;
    }
    UndoReport report = undo_rows(journal.value(), {}, dry_run, seams, lines);
    if (lines && report.result == RollbackResult::NotDone) {
        lines->push_back("Not rolled back. Do these by hand:");
        for (std::string& step : report.manual_steps) lines->push_back(std::move(step));
    }
    return report.result;
}

}  // namespace echo::nevr

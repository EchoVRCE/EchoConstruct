#pragma once
// Shared by the local-ops translation units (detect, config, journal, migrate, install). Not installed.
#include <echo/distribution/nevr_layout.hpp>
#include <echo/nevr/nevr_local.hpp>

#include <cstddef>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace echo::nevr::detail {

namespace fs = std::filesystem;

inline constexpr std::string_view kNevrProductName = "nEVR runtime";
inline constexpr std::wstring_view kHostDll = L"BugSplat64.dll";
inline constexpr std::wstring_view kRuntimeDll = L"nevr-runtime.dll";
inline constexpr std::wstring_view kPluginFile = L"EchoMapLoader.dll";
inline constexpr std::wstring_view kGameExe = L"echovr.exe";

Diagnostic refusal(std::string code, std::string message, std::string subject = {});
Status     refused(std::string code, std::string message, std::string subject = {});
std::string first_message(const Status&);
template <class T> std::string first_message(const Result<T>& r) {
    return r.diagnostics().empty() ? std::string("failed") : r.diagnostics().front().message;
}

Result<std::string> sha256_file(const fs::path&);   // lowercase hex; streams the file
std::string         sha256_bytes(std::string_view);
std::string         sha256_or_empty(const fs::path&);
FileFacts           file_facts(const fs::path&);     // present, sha256, VERSIONINFO ProductName / ProductVersion
bool                file_exists(const fs::path&);

Result<std::string> read_text(const fs::path&);
Status write_file_atomic(const fs::path& target, std::string_view bytes);    // <target>.echoconstruct.tmp, then replace
Status copy_verified(const fs::path& from, const fs::path& to, std::string_view sha256);   // replaces `to`
bool   delete_file(const fs::path&);   // DeleteFileW: fails on a read-only file, as Program Files does
std::map<std::string, std::string> parse_key_values(std::string_view text);   // key=value lines; # comments

std::string utc_stamp();                                // yyyymmddThhmmssZ
fs::path    create_backup_dir(const fs::path& loader_root);   // backup\<stamp>[-n], created

LocalSeams with_defaults(LocalSeams);
int compare_versions(std::string_view a, std::string_view b);   // dotted numbers: -1, 0, 1

// The journal (§4.7): backup\<ts>\journal.tsv. Every row is written before its action and its result after,
// each time through a whole-file atomic replace, so a killed editor leaves a journal rollback can read.
struct JournalRow {
    std::string step, action;   // action: host, backup, put, stash, move, config, run, delete_tree, note
    fs::path    from, to;
    std::string sha256, result;
};
struct JournalMeta { fs::path bin_dir, nevr_root, package_dir, installer; std::string version; };

class Journal {
public:
    static Result<Journal> create(const fs::path& backup_dir, JournalMeta);
    static Result<Journal> load(const fs::path& journal_file);
    Result<std::size_t> add(JournalRow);                          // written before the action runs
    Status      set_result(std::size_t row, std::string result);  // written after it
    const std::vector<JournalRow>& rows() const { return rows_; }
    const JournalMeta& meta() const { return meta_; }
    const fs::path&    file() const { return file_; }
    fs::path           backup_dir() const { return file_.parent_path(); }
    Status flush() const;
private:
    fs::path                file_;
    JournalMeta             meta_;
    std::vector<JournalRow> rows_;
    mutable Status          write_error_;
};

// Undoes the rows whose step is in `steps` (all when empty), in reverse. State-based and idempotent: a row whose
// action never ran, or was already undone, needs nothing. A row whose live bytes are not the journaled ones is refused.
struct UndoReport { RollbackResult result = RollbackResult::NotNeeded; std::vector<std::string> manual_steps; };
UndoReport undo_rows(Journal&, const std::set<std::string>& steps, bool dry_run, const LocalSeams&,
                     std::vector<std::string>* lines);

// One installer run, journaled with its elevation (M3). An elevated run first re-checks the signature, and the
// installer's sha256 against `expected_sha256` when given (m7).
struct InstallerCall { RunResult run; Status status; std::size_t row = 0; };
InstallerCall run_installer_journaled(Journal&, std::string step, const fs::path& installer,
                                      const std::vector<std::wstring>& args, const LocalSeams&,
                                      std::string_view expected_sha256);

// §3.2: the old loader's files under BIN, moved into backup\<ts>\game\.
std::vector<fs::path> legacy_files(const fs::path& bin_dir);
Status stash_legacy(Journal&, const fs::path& bin_dir);
struct MigrationReport { std::map<std::string, MapSource> migrated; std::vector<std::string> notes; Status status; };
MigrationReport migrate_maps(Journal&, const fs::path& bin_dir, const fs::path& loader_root, MapMigrationChoice::Mode,
                             bool bin_writable);
Status clean_old_root(Journal&, const fs::path& old_root);
// <nevr_root>\content\echomaps into the loader root: every file keeps its relative path (one that differs from a file
// already there goes into the journal's backup\content-echomaps\ instead), the cache is deleted, the emptied folder removed.
// Journaled as `relocate`, which a rollback leaves alone: moving the maps back would make nevr refuse its content packs again.
MigrationReport migrate_content_root(Journal&, const fs::path& old_root, const fs::path& loader_root);

// An edit of ROOT\config.yaml: validated, the old file copied into `backup_dir` (a new backup folder when empty and
// a write is needed), then written through a tmp file and a replace; journaled as `config` when a journal is given.
using ConfigEdit = std::function<Result<std::string>(std::string_view)>;
Status apply_config(Journal*, const std::string& step, const fs::path& nevr_root, fs::path backup_dir, const ConfigEdit&);

fs::path old_echomaps_root(const fs::path& nevr_root);   // %LOCALAPPDATA%\EchoMaps, from <LOCALAPPDATA>\nevr\echovr
fs::path content_echomaps_root(const fs::path& nevr_root);   // <nevr_root>\content\echomaps, the loader root before it moved

}  // namespace echo::nevr::detail

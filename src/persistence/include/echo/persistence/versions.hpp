#pragma once
// W4-SHARE: a project's versions. A version is one file in `<project dir>/.versions/`, written by the caller's writer
// (the same persist::save every Save runs), every file named after it (its sidecars, which pruning removes with it),
// and a one-line JSON note `<version>.version.json`: label, kind, content hash and bytes.
// Manual versions are kept forever; the newest kKeptExportVersions export versions are kept.
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <echo/foundation/primitives.hpp>

namespace echo::persist {

enum class VersionKind : u8 { Manual, Export, BeforeRestore };

inline constexpr std::size_t      kKeptExportVersions = 20;
inline constexpr std::string_view kBeforeRestoreLabel = "Before restore";

struct VersionInfo {
    std::filesystem::path file;
    std::string           label;
    VersionKind           kind{VersionKind::Manual};
    u64                   content_hash{};   // FNV-1a of the version file: equal hashes are the same project
    u64                   bytes{};      // the version file and its sidecars
    std::string           saved_utc;    // "2026-11-12 21:04:09"
    std::string           note;         // what changed, in the map maker's words; "" for none and for older versions
};

// Writes the whole project to the given path, sidecars included; the version holds what it wrote.
using ProjectWriter = std::function<Status(const std::filesystem::path&)>;

// `<project dir>/.versions/<map>/`. Versions from before a map had a folder of its own there lie loose in `.versions` and
// name no owner: they are listed for every map of the folder, and no map ever removes them.
std::filesystem::path versions_dir(const std::filesystem::path& project);
// "Door test 2!" -> "door-test-2"; empty or all punctuation -> "version".
std::string version_slug(std::string_view label);

// Refuses a never-saved project (empty path). A failed write leaves nothing listed.
Result<VersionInfo> save_version(const std::filesystem::path& project, std::string_view label, VersionKind, const ProjectWriter&);
// Export versions only: nullopt (nothing kept) when the project written equals the newest version of any kind.
Result<std::optional<VersionInfo>> save_export_version(const std::filesystem::path& project, const ProjectWriter&);

// Newest first, the loose ones included. A version whose note does not read is listed by its file name, kind Manual.
std::vector<VersionInfo> list_versions(const std::filesystem::path& project);
u64 versions_bytes(const std::filesystem::path& project);
// Bumped whenever a version or its note is written or removed, so a cached list knows to read again.
u64 versions_generation() noexcept;
// Replaces the version's note ("" clears it). The version file itself is not touched, so its hash stays.
Status set_version_note(const std::filesystem::path& version, std::string_view note);

// Saves the current state as "Before restore" through `backup`, and only when that landed calls `open` on `version`.
// A failed backup refuses the restore: the current work is never left without a version.
using VersionOpener = std::function<Status(const std::filesystem::path&)>;
Status restore_version(const std::filesystem::path& project, const std::filesystem::path& version, const ProjectWriter& backup,
                       const VersionOpener& open);

inline bool g_mutant_restore_no_backup = false;   // --version-mutant restore-no-backup
inline bool g_mutant_export_no_dedup   = false;   // --version-mutant export-no-dedup
inline bool g_mutant_skip_version_write = false;  // --version-mutant skip-write: save_version never calls the writer
inline bool g_mutant_version_note_dropped = false;   // --mutant note-dropped: a version's note is never written

}  // namespace echo::persist

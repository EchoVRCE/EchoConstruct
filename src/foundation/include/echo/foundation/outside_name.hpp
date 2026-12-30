#pragma once

// Names that come out of files other people made (share files, map projects, models, archives). Such a name is data:
// it becomes part of a path only through these functions.

#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace echo {

// `name` is one file or folder name that Windows keeps exactly as written: no separator, drive, alternate stream,
// wildcard or control character, no "." or "..", no device (CON, com1.obj), no trailing dot or space, valid UTF-8, at most 120 bytes.
bool is_plain_file_name(std::string_view name);

// Plain names joined by '/': "sounds/door.wav".
bool is_plain_relative_path(std::string_view path);

// `folder`/`name`, when `name` is plain and the path stays directly inside `folder` with every link and junction followed.
// `folder` must exist.
std::optional<std::filesystem::path> path_inside(const std::filesystem::path& folder, std::string_view name);

// Whether something has this path: a file, a folder, or a link, also one that leads nowhere.
bool path_is_taken(const std::filesystem::path& path);

// Whether a file made by somebody else may name `reference` at all. A share on another computer in any spelling, a drive
// letter that stands for one, a device and an alternate stream are refused. Asks nothing of the path itself, so a server
// is never contacted: Windows would hand it the user's login hash.
bool is_local_reference(const std::filesystem::path& reference);

// The drive letters that stand for a folder on another computer, such as "NZ".
std::string network_drive_letters();

// What follows decides what is "from somebody else": everything this computer has no record of. The records are lists in
// the app data folder, so no project can say of itself that it is the user's own.

// The files on this computer the user has chosen, in this run or an earlier one (kept in the app data folder).
// A project names its source files by full path, and only these are looked for or read. `file` may be anything.
bool is_chosen_file(const std::filesystem::path& file);
// A file on another computer counts for this run only: after a restart the user chooses it again.
void note_chosen_files(std::span<const std::filesystem::path> files);
// Whether `file` is part of what came with the project: inside its folder, on this computer, through no link.
bool lies_beside_project(const std::filesystem::path& project, const std::filesystem::path& file);

// Scripts saved by this editor, or allowed to run by the user, by the sha256 of their text. A copy in another place is
// still known, and a changed one is not.
bool is_known_script(const std::string& sha256);
void note_known_scripts(std::span<const std::string> sha256);

// The projects that were on this computer before it kept these lists: known as they were then, by size and write time.
// start_earlier_projects is true once, on the first start with the lists.
bool start_earlier_projects();
void note_earlier_projects(std::span<const std::filesystem::path> projects);
bool is_earlier_project(const std::filesystem::path& project);

// The user said no to the files this project names; it is not asked again.
bool files_were_declined(const std::filesystem::path& project);
void note_files_declined(const std::filesystem::path& project);

}  // namespace echo

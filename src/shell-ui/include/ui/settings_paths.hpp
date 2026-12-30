#pragma once
// How the settings file names the files the editor reads. The tables that ship beside the executable
// (level_roster.tsv, symbol_pool.txt, ...) belong to that install: an install that is moved, or replaced
// by a newer one in another folder, must find its own copies, never a dead path or an old install's.
#include <filesystem>
#include <string>
#include <string_view>

namespace echo::ui {

// The settings text for `file`: relative to `install_dir` when the file lies inside it, the whole path
// otherwise (a file the user chose). UTF-8.
std::string stored_setting_path(const std::filesystem::path& file, const std::filesystem::path& install_dir);

// The file a stored setting names, or empty when the editor must resolve it from the install again:
// the file is gone, or the setting is an absolute path to a copy of `shipped_name` outside
// `install_dir` (written by an older version, or by another install).
std::filesystem::path restored_setting_path(std::string_view stored, const std::filesystem::path& install_dir,
                                            std::string_view shipped_name);

}  // namespace echo::ui

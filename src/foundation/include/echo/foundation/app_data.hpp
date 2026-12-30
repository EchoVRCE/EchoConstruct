#pragma once

// <app data>, the editor's per-user folder under %LOCALAPPDATA%: EchoConstruct, or an existing EchoEditor
// folder (the editor's old name) used in place for reading and writing. Nothing renames, moves or copies
// the old folder: it holds the user's corpus setting, Recovery autosaves and bake cache.
// When both exist, their contents decide, never existence alone: EchoConstruct wins once it holds the
// user's settings or Recovery autosaves; otherwise an EchoEditor holding any of the user's data wins, so a
// folder the editor merely made (empty, crashes only, caches and logs) cannot hide the user's own.
// Once migrate_app_data (app_data_migration.hpp) has copied the small files over, EchoConstruct carries
// the marker and wins outright; while a copy into it is unfinished (its staging folder exists) EchoEditor stays.
// ECHO_APP_DATA names the folder itself and replaces all of this, so a second copy of the editor can run without
// touching the user's own. It must be absolute: the editor refuses to start on any other value, and here one
// gives an empty path, never the user's folder.
// Every per-user path the editor keeps goes through here; tools\app_data_root.ps1 mirrors the rule.

#include <cstdlib>
#include <filesystem>
#include <system_error>

namespace echo {

inline constexpr const wchar_t* kAppDataFolderName = L"EchoConstruct";
inline constexpr const wchar_t* kOldAppDataFolderName = L"EchoEditor";
inline constexpr const wchar_t* kAppDataMigratedMarker = L".migrated-from-EchoEditor";
inline constexpr const wchar_t* kAppDataMigrationStaging = L".migrating";

namespace app_data_detail {

inline bool has_entries(const std::filesystem::path& folder) {
    std::error_code ec;
    return std::filesystem::is_directory(folder, ec) && !std::filesystem::is_empty(folder, ec) && !ec;
}

inline bool holds_user_work(const std::filesystem::path& folder) {
    std::error_code ec;
    return std::filesystem::is_regular_file(folder / L"echo_editor.ini", ec) || has_entries(folder / L"Recovery");
}

inline bool holds_user_data(const std::filesystem::path& folder) {
    return holds_user_work(folder) || has_entries(folder / L"bake-cache") || has_entries(folder / L"corpus");
}

}  // namespace app_data_detail

inline std::filesystem::path resolve_app_data_root(const std::filesystem::path& local_app_data) {
    const std::filesystem::path current = local_app_data / kAppDataFolderName;
    const std::filesystem::path legacy = local_app_data / kOldAppDataFolderName;
    std::error_code             ec;
    if (!std::filesystem::is_directory(legacy, ec)) return current;
    if (!std::filesystem::is_directory(current, ec)) return legacy;
    if (std::filesystem::is_regular_file(current / kAppDataMigratedMarker, ec)) return current;
    if (std::filesystem::exists(current / kAppDataMigrationStaging, ec)) return legacy;
    using namespace app_data_detail;
    return holds_user_work(current) || !holds_user_data(legacy) ? current : legacy;
}

// ECHO_APP_DATA as it was given; empty when it is not set.
inline std::filesystem::path chosen_app_data() {
    wchar_t*              value = nullptr;
    std::size_t           length = 0;
    std::filesystem::path chosen;
    if (_wdupenv_s(&value, &length, L"ECHO_APP_DATA") == 0 && value != nullptr) {
        chosen = value;
        std::free(value);
    }
    return chosen;
}

// `usual`, for the folders the editor keeps outside app_data_root(), or `inside` of the ECHO_APP_DATA folder.
inline std::filesystem::path app_data_place(const std::filesystem::path& inside, const std::filesystem::path& usual) {
    const std::filesystem::path chosen = chosen_app_data();
    if (chosen.empty()) return usual;
    return chosen.is_absolute() ? chosen / inside : std::filesystem::path();
}

// Empty when neither ECHO_APP_DATA nor LOCALAPPDATA is set.
inline std::filesystem::path app_data_root() {
    if (const std::filesystem::path chosen = chosen_app_data(); !chosen.empty()) {
        return chosen.is_absolute() ? chosen : std::filesystem::path();
    }
    wchar_t*              value = nullptr;
    std::size_t           length = 0;
    std::filesystem::path local_app_data;
    if (_wdupenv_s(&value, &length, L"LOCALAPPDATA") == 0 && value != nullptr) {
        local_app_data = value;
        std::free(value);
    }
    return local_app_data.empty() ? std::filesystem::path() : resolve_app_data_root(local_app_data);
}

}  // namespace echo

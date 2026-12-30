#include <echo/foundation/app_data_migration.hpp>

#include <echo/foundation/app_data.hpp>

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cwctype>
#include <fstream>
#include <iterator>
#include <system_error>

namespace echo {
namespace {

namespace fs = std::filesystem;

constexpr const wchar_t* kReadmeName = L"README - settings moved to EchoConstruct.txt";

std::string utf8(const fs::path& path) {
    const std::u8string text = path.generic_u8string();
    return {text.begin(), text.end()};
}

bool read_bytes(const fs::path& file, std::string& out) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return !in.bad();
}

bool same_bytes(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    const std::uintmax_t size_a = fs::file_size(a, ec);
    if (ec) return false;
    const std::uintmax_t size_b = fs::file_size(b, ec);
    if (ec || size_a != size_b) return false;
    std::string bytes_a;
    std::string bytes_b;
    return read_bytes(a, bytes_a) && read_bytes(b, bytes_b) && bytes_a == bytes_b;
}

bool write_text(const fs::path& file, const std::string& text) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << text;
    out.close();
    return !out.fail();
}

bool is_settings_file(const fs::path& name) {
    std::wstring lower = name.native();
    for (wchar_t& c : lower) c = static_cast<wchar_t>(std::towlower(c));
    return lower.ends_with(L".ini") || lower.ends_with(L".ini.bak");
}

bool list_small_files(const fs::path& legacy, std::vector<fs::path>& files, std::string& error) {
    std::error_code ec;
    for (fs::directory_iterator it(legacy, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file(ec) && is_settings_file(it->path().filename())) files.push_back(it->path().filename());
    }
    if (ec) {
        error = "could not list " + utf8(legacy) + ": " + ec.message();
        return false;
    }
    for (const wchar_t* folder : {L"Recovery", L"crashes"}) {
        const fs::path root = legacy / folder;
        if (!fs::is_directory(root, ec)) continue;
        for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
            if (it->is_regular_file(ec)) files.push_back(it->path().lexically_relative(legacy));
        }
        if (ec) {
            error = "could not list " + utf8(root) + ": " + ec.message();
            return false;
        }
    }
    std::sort(files.begin(), files.end());
    return true;
}

fs::path free_aside_name(const fs::path& dest) {
    for (int n = 1;; ++n) {
        fs::path candidate = dest;
        candidate += n == 1 ? std::wstring(L".before-migration") : L".before-migration-" + std::to_wstring(n);
        std::error_code ec;
        if (!fs::exists(fs::symlink_status(candidate, ec))) return candidate;
    }
}

std::string readme_text(const std::vector<fs::path>& copied) {
    std::string text =
        "EchoConstruct is the new name of this editor, and it now keeps its settings in the EchoConstruct folder\r\n"
        "beside this one. These files were copied there; the copies here were left exactly as they were:\r\n\r\n";
    for (const fs::path& file : copied) text += "  " + utf8(file) + "\r\n";
    text +=
        "\r\nThe game data the editor extracted, in the corpus folder here, did not move. The settings still point at it\r\n"
        "and the editor still reads it from here, so do not delete or move the corpus folder.\r\n"
        "The other folders here (bake-cache, cache, logs and the like) are no longer used; EchoConstruct rebuilds them.\r\n";
    return text;
}

// Holds the session-wide lock so two editors starting together do not move the same files.
class MigrationLock {
public:
    MigrationLock() : mutex_(CreateMutexW(nullptr, FALSE, L"Local\\EchoConstruct.AppDataMigration")) {
        if (mutex_ != nullptr) {
            const DWORD waited = WaitForSingleObject(mutex_, 60'000);
            held_ = waited == WAIT_OBJECT_0 || waited == WAIT_ABANDONED;
        }
    }
    ~MigrationLock() {
        if (held_) ReleaseMutex(mutex_);
        if (mutex_ != nullptr) CloseHandle(mutex_);
    }
    MigrationLock(const MigrationLock&) = delete;
    MigrationLock& operator=(const MigrationLock&) = delete;
    bool held() const { return held_; }

private:
    HANDLE mutex_;
    bool   held_ = false;
};

AppDataMigration migrate_locked(const fs::path& local_app_data) {
    AppDataMigration result;
    const fs::path   current = local_app_data / kAppDataFolderName;
    const fs::path   legacy = local_app_data / kOldAppDataFolderName;
    std::error_code  ec;
    // With the marker present the resolver already picks EchoConstruct; checked again under the lock.
    if (!fs::is_directory(legacy, ec) || resolve_app_data_root(local_app_data) != legacy) {
        if (fs::is_regular_file(current / kAppDataMigratedMarker, ec)) result.outcome = AppDataMigrationOutcome::AlreadyDone;
        return result;
    }

    auto fail = [&](std::string why) {
        result.outcome = AppDataMigrationOutcome::Failed;
        result.error = std::move(why);
        return result;
    };
    auto failed_on = [&](const std::string& what, const fs::path& path) { return fail(what + " " + utf8(path) + ": " + ec.message()); };

    // The staging folder exists before any file lands in EchoConstruct, so the resolver keeps EchoEditor
    // until the marker is written. It only ever holds copies, so a leftover from a stopped run is cleared.
    const fs::path staging = current / kAppDataMigrationStaging;
    fs::remove_all(staging, ec);
    if (ec) return failed_on("could not clear", staging);
    fs::create_directories(staging, ec);
    if (ec) return failed_on("could not create", staging);

    std::vector<fs::path> files;
    std::string           error;
    if (!list_small_files(legacy, files, error)) return fail(error);
    for (const fs::path& relative : files) {
        const fs::path copy = staging / relative;
        fs::create_directories(copy.parent_path(), ec);
        if (!ec) fs::copy_file(legacy / relative, copy, fs::copy_options::overwrite_existing, ec);
        if (ec) return failed_on("could not copy", legacy / relative);
        if (!same_bytes(legacy / relative, copy)) return fail("the copy of " + utf8(legacy / relative) + " does not match the original");
    }

    for (const fs::path& relative : files) {
        const fs::path copy = staging / relative;
        const fs::path dest = current / relative;
        fs::create_directories(dest.parent_path(), ec);
        if (ec) return failed_on("could not create", dest.parent_path());
        if (fs::exists(fs::symlink_status(dest, ec))) {
            if (same_bytes(dest, copy)) {   // placed by a run that stopped before its marker
                fs::remove(copy, ec);
                if (ec) return failed_on("could not remove", copy);
                continue;
            }
            const fs::path aside = free_aside_name(dest);
            fs::rename(dest, aside, ec);
            if (ec) return failed_on("could not set aside", dest);
            result.set_aside.push_back(aside.lexically_relative(current));
        }
        fs::rename(copy, dest, ec);
        if (ec) return failed_on("could not move into place", dest);
    }

    std::string listing = "Copied from EchoEditor, which was left unchanged:\n";
    for (const fs::path& relative : files) listing += utf8(relative) + "\n";
    const fs::path marker = current / kAppDataMigratedMarker;
    fs::path       marker_temp = marker;
    marker_temp += L".tmp";
    if (!write_text(marker_temp, listing)) return fail("could not write " + utf8(marker_temp));
    fs::rename(marker_temp, marker, ec);
    if (ec) return failed_on("could not write", marker);

    result.outcome = AppDataMigrationOutcome::Migrated;
    result.copied = std::move(files);
    fs::remove_all(staging, ec);
    if (ec) result.notes.push_back("could not remove the emptied " + utf8(staging) + ": " + ec.message());
    const fs::path readme = legacy / kReadmeName;
    if (!fs::exists(readme, ec) && !write_text(readme, readme_text(result.copied))) result.notes.push_back("could not write " + utf8(readme));
    return result;
}

const char* outcome_name(AppDataMigrationOutcome outcome) {
    switch (outcome) {
    case AppDataMigrationOutcome::NotNeeded: return "not needed";
    case AppDataMigrationOutcome::AlreadyDone: return "already done";
    case AppDataMigrationOutcome::Migrated: return "moved";
    case AppDataMigrationOutcome::Failed: return "FAILED, EchoEditor stays in use this session and the next start tries again";
    }
    return "?";
}

}  // namespace

AppDataMigration migrate_app_data(const fs::path& local_app_data) {
    const auto       start = std::chrono::steady_clock::now();
    AppDataMigration result;
    std::error_code  ec;
    if (!fs::is_regular_file(local_app_data / kAppDataFolderName / kAppDataMigratedMarker, ec)) {
        const MigrationLock lock;
        if (lock.held()) {
            result = migrate_locked(local_app_data);
        } else {
            result.outcome = AppDataMigrationOutcome::Failed;
            result.error = "another EchoConstruct held the app data move for a minute";
        }
    } else {
        result.outcome = AppDataMigrationOutcome::AlreadyDone;
    }
    result.milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    return result;
}

AppDataMigration migrate_app_data_at_startup() {
    if (!chosen_app_data().empty()) return {};
    wchar_t*    value = nullptr;
    std::size_t length = 0;
    fs::path    local_app_data;
    if (_wdupenv_s(&value, &length, L"LOCALAPPDATA") == 0 && value != nullptr) {
        local_app_data = value;
        std::free(value);
    }
    if (local_app_data.empty()) return {};
    AppDataMigration result = migrate_app_data(local_app_data);
    if (result.outcome != AppDataMigrationOutcome::Migrated && result.outcome != AppDataMigrationOutcome::Failed) return result;

    std::string line = std::string("app data move from EchoEditor to EchoConstruct: ") + outcome_name(result.outcome) + "; " +
                       std::to_string(result.copied.size()) + " files copied, " + std::to_string(result.set_aside.size()) + " set aside, " +
                       std::to_string(static_cast<long long>(result.milliseconds)) + " ms";
    if (!result.error.empty()) line += "; " + result.error;
    for (const std::string& note : result.notes) line += "; " + note;
    line += "\n";
    OutputDebugStringA(line.c_str());
    // Always EchoConstruct's log: EchoEditor is never written to, even when the move failed.
    const fs::path  logs = local_app_data / kAppDataFolderName / L"logs";
    std::error_code ec;
    fs::create_directories(logs, ec);
    std::ofstream(logs / L"app_data_migration.log", std::ios::binary | std::ios::app) << line;
    return result;
}

}  // namespace echo

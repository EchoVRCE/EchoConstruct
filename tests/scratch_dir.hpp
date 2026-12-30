#pragma once

#include <process.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

// As <windows.h> declares it, whose macros not every test can take.
struct HINSTANCE__;
extern "C" __declspec(dllimport) unsigned long __stdcall GetModuleFileNameW(HINSTANCE__*, wchar_t*, unsigned long);

namespace echo::test {

// <temp>/emk2: every test scratch folder lives under it, so a run that leaves anything elsewhere in
// %TEMP% is visibly at fault (tools/par_check.ps1 watches for exactly that).
inline std::filesystem::path scratch_base() { return std::filesystem::temp_directory_path() / "emk2"; }

// Folders a crashed run left behind are reaped after this long; no suite runs anywhere near it.
inline constexpr std::chrono::hours kStaleScratchAge{24 * 7};

// The \\?\ form of `path`, which reaches past MAX_PATH even in a process without long-path support
// (a build without the manifest must still clear what a long-path run filed).
inline std::filesystem::path extended_length(const std::filesystem::path& path) {
    namespace fs = std::filesystem;
    if (path.native().starts_with(L"\\\\?\\")) return path;
    std::error_code ec;
    std::wstring full = fs::absolute(path, ec).lexically_normal().make_preferred().native();
    if (ec) return path;
    while (full.size() > 3 && full.back() == L'\\') full.pop_back();
    if (full.starts_with(L"\\\\")) return fs::path(L"\\\\?\\UNC\\" + full.substr(2));
    return fs::path(L"\\\\?\\" + full);
}

// remove_all that never follows a junction or symlink: a fake-install junction a test planted is
// unlinked, and what it points at (maybe a real game folder) is left alone.
inline void remove_tree(const std::filesystem::path& path) {
    namespace fs = std::filesystem;
    const fs::path full = extended_length(path);
    std::error_code ec;
    if (fs::symlink_status(full, ec).type() == fs::file_type::directory) {
        for (fs::directory_iterator it(full, ec), end; !ec && it != end; it.increment(ec)) remove_tree(it->path());
    }
    fs::remove(full, ec);
}

inline void reap_stale_scratch(const std::filesystem::path& suite_dir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto cutoff = fs::file_time_type::clock::now() - kStaleScratchAge;
    for (fs::directory_iterator it(suite_dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entry_ec;
        if (!it->is_directory(entry_ec)) continue;
        const auto written = fs::last_write_time(it->path(), entry_ec);
        if (!entry_ec && written < cutoff) remove_tree(it->path());
    }
}

// <temp>/emk2/<suite>/<pid>-<seq>, created fresh and owned by this process alone. Parallel runs
// of one suite from several worktrees used to share a fixed folder and wipe each other's files
// mid-run. A name already on disk (a dead process with a reused pid) is skipped, never reused.
inline std::filesystem::path make_scratch_dir(std::string_view suite) {
    namespace fs = std::filesystem;
    static std::atomic<unsigned> next_seq{0};
    const fs::path suite_dir = scratch_base() / std::string(suite);
    fs::create_directories(suite_dir);
    reap_stale_scratch(suite_dir);
    const std::string pid = std::to_string(_getpid());
    for (;;) {
        fs::path dir = suite_dir / (pid + "-" + std::to_string(next_seq++));
        if (fs::create_directory(dir)) return dir;
    }
}

// A make_scratch_dir folder removed when it goes out of scope; ECHO_KEEP_SCRATCH=1 keeps it for a
// post-mortem, and so does keep() (a failing test calls it). A run that crashes leaves its folder for the next run's reaper.
class ScratchDir {
public:
    explicit ScratchDir(std::string_view suite) : path_(make_scratch_dir(suite)) {}
    ~ScratchDir() {
        char* keep = nullptr;
        size_t length = 0;
        const bool keep_it = _dupenv_s(&keep, &length, "ECHO_KEEP_SCRATCH") == 0 && keep && keep[0] && keep[0] != '0';
        std::free(keep);
        if (keep_it || kept_) return;
        remove_tree(path_);
    }
    ScratchDir(const ScratchDir&) = delete;
    ScratchDir& operator=(const ScratchDir&) = delete;

    const std::filesystem::path& path() const { return path_; }
    void keep() { kept_ = true; }

private:
    std::filesystem::path path_;
    bool kept_ = false;
};

// Gives a test program started by hand a settings folder of its own before main runs, so it never writes into
// the user's script cache. tools/run_tests.ps1 sets ECHO_APP_DATA itself, and a child inherits it.
// mod_load ships beside the editor and finds the user's build tools through the real folder.
class OwnAppData {
public:
    OwnAppData() {
        std::size_t given = 0;
        if (_wgetenv_s(&given, nullptr, 0, L"ECHO_APP_DATA") == 0 && given > 1) return;
        wchar_t exe[1024]{};
        GetModuleFileNameW(nullptr, exe, 1023);
        if (_wcsicmp(std::filesystem::path(exe).stem().c_str(), L"mod_load") == 0) return;
        folder_ = std::make_unique<ScratchDir>("app_data");
        _wputenv_s(L"ECHO_APP_DATA", folder_->path().c_str());
    }

private:
    std::unique_ptr<ScratchDir> folder_;
};
inline const OwnAppData own_app_data;

}  // namespace echo::test

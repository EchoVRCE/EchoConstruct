#include <ui/settings_paths.hpp>

#include <cstdlib>
#include <system_error>

#include <echo/foundation/primitives.hpp>

namespace echo::ui {
namespace fs = std::filesystem;
namespace {

// ECHO_SETTINGS_MUTANT=absolute restores the old behaviour (settings hold whole paths, read back as
// they are) for settings_paths_tests' must-fail.
bool absolute_mutant() {
    static const bool planted = [] {
        char*       value = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&value, &length, "ECHO_SETTINGS_MUTANT") != 0 || !value) return false;
        const bool on = std::string_view(value) == "absolute";
        std::free(value);
        return on;
    }();
    return planted;
}

// `file` relative to `dir` when it lies inside it, else empty. Both are resolved first, so a different
// spelling of the same folder (case, "..", a trailing slash) still counts as inside.
fs::path inside(const fs::path& file, const fs::path& dir) {
    std::error_code ec;
    const fs::path resolved_file = fs::weakly_canonical(file, ec);
    if (ec) return {};
    const fs::path resolved_dir = fs::weakly_canonical(dir, ec);
    if (ec || resolved_dir.empty()) return {};
    const fs::path relative = resolved_file.lexically_relative(resolved_dir);
    if (relative.empty() || *relative.begin() == ".." || relative == ".") return {};
    return relative;
}

}  // namespace

std::string stored_setting_path(const fs::path& file, const fs::path& install_dir) {
    if (file.empty()) return {};
    if (!absolute_mutant()) {
        if (const fs::path relative = inside(file, install_dir); !relative.empty()) return path_utf8(relative);
    }
    return path_utf8(file);
}

fs::path restored_setting_path(std::string_view stored, const fs::path& install_dir, std::string_view shipped_name) {
    if (stored.empty()) return {};
    const fs::path value = path_from_utf8(stored);
    if (absolute_mutant()) return value;
    const fs::path file = value.is_relative() ? install_dir / value : value;
    if (value.is_absolute() && file.filename() == path_from_utf8(shipped_name) && inside(file, install_dir).empty()) return {};
    std::error_code ec;
    if (!fs::is_regular_file(file, ec)) return {};
    return file;
}

}  // namespace echo::ui

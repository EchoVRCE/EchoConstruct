#include <echo/foundation/outside_name.hpp>

#include <echo/foundation/app_data.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <mutex>
#include <string>
#include <system_error>
#include <unordered_set>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace echo {
namespace fs = std::filesystem;
namespace {

constexpr std::size_t kMaxNameBytes = 120;

// Windows opens the device for "con", "CON.txt" and "con .txt" alike, and reads superscript digits as digits.
bool is_device_name(std::string_view name) {
    std::string stem(name.substr(0, name.find('.')));
    while (!stem.empty() && stem.back() == ' ') stem.pop_back();
    for (char& ch : stem) {
        if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
    }
    if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL" || stem == "CONIN$" || stem == "CONOUT$") return true;
    if (!stem.starts_with("COM") && !stem.starts_with("LPT")) return false;
    const std::string_view port = std::string_view(stem).substr(3);
    return (port.size() == 1 && port[0] >= '0' && port[0] <= '9') || port == "\xC2\xB9" || port == "\xC2\xB2" || port == "\xC2\xB3";
}

bool is_slash(wchar_t ch) { return ch == L'\\' || ch == L'/'; }

// Reads the table of drive letters only. A mapped drive's device names its network provider, a ';' or the UNC root;
// a SUBST letter names another path.
bool is_network_drive(wchar_t letter, int depth = 0) {
    const wchar_t drive[] = {letter, L':', L'\0'};
    wchar_t       target[1024]{};
    if (QueryDosDeviceW(drive, target, static_cast<DWORD>(std::size(target))) == 0) return GetLastError() != ERROR_FILE_NOT_FOUND;
    std::wstring_view device = target;
    if (device.starts_with(L"\\??\\")) {
        device.remove_prefix(4);
        return depth == 4 || device.size() < 2 || device[1] != L':' || is_network_drive(device[0], depth + 1);
    }
    return device.find(L';') != std::wstring_view::npos || device.find(L"Redirector") != std::wstring_view::npos
           || device.find(L"Mup") != std::wstring_view::npos;
}

std::string path_key(const fs::path& path) {
    std::wstring key = path.lexically_normal().native();
    std::ranges::transform(key, key.begin(), [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });
    return path_utf8(fs::path(key));
}

// One list of keys in the editor's own data folder, a line each. Nothing a project holds can write to it.
class ListOnThisPc {
public:
    explicit ListOnThisPc(const char* file) : file_(file) {}

    bool contains(const std::string& key) {
        std::lock_guard guard(lock_);
        read_new_lines();
        return keys_.contains(key);
    }

    // A list that cannot be written costs one more question after a restart.
    void add(std::span<const std::string> keys) {
        std::lock_guard guard(lock_);
        read_new_lines();
        std::string lines;
        for (const std::string& key : keys) {
            if (key.find('\n') == std::string::npos && keys_.insert(key).second) lines += key + '\n';
        }
        const fs::path list = path();
        if (lines.empty() || list.empty()) return;
        std::error_code ec;
        fs::create_directories(list.parent_path(), ec);
        std::ofstream(list, std::ios::binary | std::ios::app) << lines;
    }

    void add_for_this_run(std::string key) {
        std::lock_guard guard(lock_);
        keys_.insert(std::move(key));
    }

    // False when there is one already.
    bool create() {
        std::lock_guard guard(lock_);
        const fs::path list = path();
        std::error_code ec;
        if (list.empty() || fs::exists(list, ec) || ec) return false;
        fs::create_directories(list.parent_path(), ec);
        return std::ofstream(list, std::ios::binary | std::ios::app).good();
    }

private:
    fs::path path() const {
        const fs::path root = app_data_root();
        return root.empty() ? root : root / file_;
    }

    // Another editor window may have added some since.
    void read_new_lines() {
        const fs::path list = path();
        std::error_code ec;
        const std::uintmax_t size = list.empty() ? 0 : fs::file_size(list, ec);
        if (ec || size <= read_) return;
        std::ifstream in(list, std::ios::binary);
        in.seekg(static_cast<std::streamoff>(read_));
        for (std::string line; std::getline(in, line) && !in.eof();) {   // a line without its end is still being written
            read_ += line.size() + 1;
            keys_.insert(std::move(line));
        }
    }

    const char*                     file_;
    std::mutex                      lock_;
    std::uintmax_t                  read_{};
    std::unordered_set<std::string> keys_;
};

ListOnThisPc& chosen_files() {
    static ListOnThisPc list("chosen_files.txt");
    return list;
}
ListOnThisPc& known_scripts() {
    static ListOnThisPc list("known_scripts.txt");
    return list;
}
ListOnThisPc& earlier_projects() {
    static ListOnThisPc list("earlier_projects.txt");
    return list;
}
ListOnThisPc& declined_projects() {
    static ListOnThisPc list("declined_projects.txt");
    return list;
}

// The project as it is now: one that is replaced or changed later has another key.
std::optional<std::string> project_stamp(const fs::path& project) {
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(project, ec);
    if (ec) return std::nullopt;
    const fs::file_time_type written = fs::last_write_time(project, ec);
    if (ec) return std::nullopt;
    return std::to_string(size) + '\t' + std::to_string(written.time_since_epoch().count()) + '\t' + path_key(project);
}

}  // namespace

bool is_plain_file_name(std::string_view name) {
    if (name.empty() || name.size() > kMaxNameBytes || name.back() == '.' || name.back() == ' ') return false;
    const bool bad = std::ranges::any_of(name, [](char ch) {
        return static_cast<unsigned char>(ch) < 0x20 || ch == 0x7F || std::string_view("<>:\"/\\|?*").find(ch) != std::string_view::npos;
    });
    return !bad && !is_device_name(name) && path_utf8(path_from_utf8(name)) == name;   // broken UTF-8 comes back changed
}

bool is_plain_relative_path(std::string_view path) {
    for (;;) {
        const std::size_t slash = path.find('/');
        if (!is_plain_file_name(path.substr(0, slash))) return false;
        if (slash == std::string_view::npos) return true;
        path.remove_prefix(slash + 1);
    }
}

std::optional<fs::path> path_inside(const fs::path& folder, std::string_view name) {
    if (!is_plain_file_name(name)) return std::nullopt;
    std::error_code ec;
    const fs::path root = fs::canonical(folder, ec);
    if (ec) return std::nullopt;
    const fs::path leaf = path_from_utf8(name);
    const fs::path resolved = fs::weakly_canonical(root / leaf, ec);
    if (ec || resolved.parent_path() != root) return std::nullopt;
    return folder / leaf;
}

bool path_is_taken(const fs::path& path) {
    std::error_code ec;
    const fs::file_type type = fs::symlink_status(path, ec).type();
    return type != fs::file_type::not_found && type != fs::file_type::none;
}

bool is_local_reference(const fs::path& reference) {
    const std::wstring& text = reference.native();
    if (text.size() >= 2 && is_slash(text[0]) && is_slash(text[1])) return false;
    const std::wstring root = reference.root_name().native();
    if (!root.empty() && (root.size() != 2 || root[1] != L':' || is_network_drive(root[0]))) return false;
    const fs::path rest = reference.relative_path();
    // "\??\UNC\server" is a share too.
    return std::ranges::none_of(rest, [](const fs::path& part) {
        return part.native().find_first_of(L":?") != std::wstring::npos || is_device_name(path_utf8(part));
    });
}

std::string network_drive_letters() {
    std::string letters;
    for (char letter = 'A'; letter <= 'Z'; ++letter) {
        if (is_network_drive(static_cast<wchar_t>(letter))) letters += letter;
    }
    return letters;
}

bool is_chosen_file(const fs::path& file) { return file.is_absolute() && chosen_files().contains(path_key(file)); }

void note_chosen_files(std::span<const fs::path> files) {
    std::vector<std::string> kept;
    for (const fs::path& file : files) {
        if (!file.is_absolute()) continue;
        if (is_local_reference(file)) kept.push_back(path_key(file));
        else chosen_files().add_for_this_run(path_key(file));
    }
    chosen_files().add(kept);
}

bool lies_beside_project(const fs::path& project, const fs::path& file) {
    const fs::path folder = project.lexically_normal().parent_path(), named = file.lexically_normal();
    if (!folder.is_absolute() || !folder.has_relative_path() || !is_local_reference(folder) || !is_local_reference(named)) return false;
    if (!path_key(named).starts_with(path_key(folder / ""))) return false;
    // A link inside the folder may lead anywhere, so it is not followed: from the folder down, one step at a time.
    fs::path at = folder;
    for (const fs::path& part : named.lexically_relative(folder)) {
        at /= part;
        std::error_code ec;
        const fs::file_type type = fs::symlink_status(at, ec).type();
        if (type == fs::file_type::symlink || type == fs::file_type::junction) return false;
        if (type == fs::file_type::not_found) break;
    }
    return true;
}

bool is_known_script(const std::string& sha256) { return known_scripts().contains(sha256); }
void note_known_scripts(std::span<const std::string> sha256) { known_scripts().add(sha256); }

bool start_earlier_projects() { return earlier_projects().create(); }

void note_earlier_projects(std::span<const fs::path> projects) {
    std::vector<std::string> stamps;
    for (const fs::path& project : projects) {
        if (std::optional<std::string> stamp = project_stamp(project)) stamps.push_back(std::move(*stamp));
    }
    earlier_projects().add(stamps);
}

bool is_earlier_project(const fs::path& project) {
    const std::optional<std::string> stamp = project_stamp(project);
    return stamp && earlier_projects().contains(*stamp);
}

bool files_were_declined(const fs::path& project) { return declined_projects().contains(path_key(project)); }
void note_files_declined(const fs::path& project) {
    const std::string key = path_key(project);
    declined_projects().add({&key, 1});
}

}  // namespace echo
